#!/usr/bin/env python3
"""Télécharge macOS depuis les serveurs d'Apple et en extrait les fichiers utiles. Appelé par installer.sh --telecharger.

Usage : telecharger-macos.py DOSSIER [systeme] [cryptex]      (ou --disponible : l'installateur est-il toujours en ligne ?)
  DOSSIER/systeme          volume Système (sans les pilotes, noyaux et fonds d'écran, inutiles ici)
  DOSSIER/modele           modèle neuf de /private/etc
  DOSSIER/dyld-cache       bibliothèques x86_64h
  DOSSIER/cryptex          reste du cryptex (WebKit, Safari…)

L'installateur complet (InstallAssistant.pkg, 18 Go) est lu à distance, par morceaux : 10 Go suffisent. Il s'emboîte ainsi :
  .pkg (xar) > SharedSupport.dmg (UDIF non compressé) > HFS+ > .zip > AssetData/payloadv2
    payload.NNN                            volume Système : Apple Archive dans un conteneur pbzx (xz)
    links.txt                              fichiers identiques, présents une seule fois dans les payload
    fixup.manifest                         liste complète des fichiers du volume
    image_patches/cryptex-system-x86_64    image APFS, dont les fichiers compressés sont fournis décompressés
Chaque morceau est contrôlé (CRC-32 du .zip), puis supprimé une fois extrait. Relancé, le programme reprend où il en était.
"""
import bisect, http.client, io, json, lzma, mmap, os, plistlib, re, shutil, signal, struct, sys, threading, time, zipfile, zlib
from concurrent.futures import ProcessPoolExecutor, ThreadPoolExecutor, as_completed
from urllib.parse import urlsplit

BUILD = '25G332'  # macOS 26.7.2
URL = ('https://swcdn.apple.com/content/downloads/38/31/142-50020-A_7SHECS0ACF/ncy3h2j7nwse4aoz0rjot59fp0z9s4yf3o/'
       'InstallAssistant.pkg')
PV2 = 'AssetData/payloadv2/'
MODELE = 'System/Library/Templates/Data/private/etc'
U = struct.unpack_from


def T(fr, en):
    e = os.environ.get
    v = e('LC_ALL') or e('LC_MESSAGES') or e('LANG') or ''
    v = e('OPENMAC_LANGUE') or (v if v in ('', 'C', 'POSIX') or v.startswith('C.') else e('LANGUAGE') or v)
    return fr if v.lower().startswith('fr') else en


class Erreur(Exception):
    pass


# ---------------------------------------------------------------- lecture à distance
class Distant:
    """fichier lu par requêtes partielles, avec reprise après une coupure"""

    def __init__(self, url, essais=8):
        u = urlsplit(url)
        self.hote, self.chemin, self.con, self.essais = u.hostname, u.path, None, essais

    def flux(self, o, l):
        echecs = 0
        while l:
            try:
                if not self.con:
                    self.con = http.client.HTTPSConnection(self.hote, timeout=30)
                self.con.request('GET', self.chemin, headers={'Range': f'bytes={o}-{o + l - 1}'})
                r = self.con.getresponse()
                if r.status in (403, 404, 410):
                    raise Erreur(T(f'Apple ne propose plus ce macOS ({BUILD}) au téléchargement (réponse {r.status}).', f'Apple no longer offers this macOS ({BUILD}) for download (response {r.status}).'))
                if r.status != 206:
                    raise OSError(f'réponse {r.status}')
                while l:
                    b = r.read(min(l, 1 << 20))
                    if not b:
                        raise OSError('connexion coupée')
                    o += len(b)
                    l -= len(b)
                    echecs = 0
                    yield b
                r.read()
            except (OSError, http.client.HTTPException) as e:
                if self.con:
                    self.con.close()
                self.con = None
                echecs += 1
                if echecs > self.essais:
                    raise Erreur(T(f'connexion au serveur d’Apple impossible ou coupée ({e}). Relance le script : il reprendra.', f'could not reach Apple’s server, or the connection was lost ({e}). Run the script again: it will resume.')) from None
                time.sleep(min(2 ** echecs, 30))

    def lire(self, o, l):
        return b''.join(self.flux(o, l))


class Installateur:
    """le .zip enfoui dans InstallAssistant.pkg"""

    def __init__(self, url):
        self.d = d = Distant(url)
        magie, hs, _, tc, _, _ = struct.unpack('>4sHHQQI', d.lire(0, 28))
        if magie != b'xar!':
            raise Erreur(T("InstallAssistant.pkg n'a pas le format attendu.", 'InstallAssistant.pkg does not have the expected format.'))
        toc = zlib.decompress(d.lire(hs, tc)).decode()
        dmgs = [(int(re.search(r'<length>(\d+)', x)[1]), hs + tc + int(re.search(r'<offset>(\d+)', x)[1]))
                for x in re.findall(r'<data>.*?</data>', toc, re.S)]
        taille, debut = max(dmgs)  # SharedSupport.dmg, de loin le plus gros
        k = d.lire(debut + taille - 512, 512)
        if k[:4] != b'koly':
            raise Erreur(T("SharedSupport.dmg n'a pas le format attendu.", 'SharedSupport.dmg does not have the expected format.'))
        donnees, = U('>Q', k, 24)
        po, pl = U('>QQ', k, 216)
        self.zones, hfs = [], None
        for b in plistlib.loads(d.lire(debut + po, pl))['resource-fork']['blkx']:
            t = b['Data']
            s0, _, do = U('>QQQ', t, 8)
            if 'Apple_HFS' in b['Name']:
                hfs = s0 * 512
            for j in range(U('>I', t, 200)[0]):
                genre, _, sn, sc, co, _ = U('>IIQQQQ', t, 204 + 40 * j)
                if genre in (0, 1, 2) and sc:
                    self.zones.append(((s0 + sn) * 512, sc * 512, debut + donnees + do + co if genre == 1 else None))
                elif genre not in (0, 2, 0x7ffffffe, 0xffffffff) and sc:
                    raise Erreur(T('SharedSupport.dmg est compressé : ce format n’est pas géré.', 'SharedSupport.dmg is compressed: this format is not supported.'))
        self.zones.sort()
        self.debuts, self.hfs = [z[0] for z in self.zones], hfs

        # HFS+ : le plus gros fichier du catalogue est l'archive .zip
        v = b''.join(self._morceaux(hfs + 1024, 512))
        self.bloc, = U('>I', v, 40)
        l, self.ext = self._fourche(v[272:352])
        cat, gros = b''.join(self._lire(0, l)), (0, None)
        taille_noeud, = U('>H', cat, 32)
        feuille, = U('>I', cat, 24)
        while feuille:
            n = cat[feuille * taille_noeud:(feuille + 1) * taille_noeud]
            feuille, = U('>I', n)
            for i in range(U('>H', n, 10)[0]):
                o, = U('>H', n, taille_noeud - 2 * (i + 1))
                lc, = U('>H', n, o)
                o += 2 + lc + (lc & 1)
                if n[o:o + 2] == b'\0\2':
                    gros = max(gros, self._fourche(n[o + 88:o + 168]))
        self.taille, self.ext = gros
        self.zip = zipfile.ZipFile(io.BufferedReader(_Vue(self), 1 << 20))
        info = plistlib.loads(self.zip.read('AssetData/Info.plist'))
        if info.get('Build') != BUILD:
            raise Erreur(T(f'version inattendue : {info.get("Build")} au lieu de {BUILD}', f'unexpected version: {info.get("Build")} instead of {BUILD}'))

    @staticmethod
    def _fourche(b):
        return U('>Q', b)[0], [U('>II', b, 16 + 8 * i) for i in range(8)]

    def _segments(self, a, l):  # position dans l'image -> positions dans le .pkg
        while l:
            z = self.zones[bisect.bisect_right(self.debuts, a) - 1]
            o = a - z[0]
            m = min(l, z[1] - o)
            if m <= 0:
                raise Erreur(T('SharedSupport.dmg : lecture hors de l’image', 'SharedSupport.dmg: read outside the image'))
            yield (None if z[2] is None else z[2] + o), m
            a += m
            l -= m

    def _morceaux(self, a, l):
        for o, m in self._segments(a, l):
            if o is None:
                yield bytes(m)
            else:
                yield from self.d.flux(o, m)

    def _lire(self, o, l):  # dans le fichier HFS+ courant
        for debut, n in self.ext:
            n *= self.bloc
            if o >= n:
                o -= n
                continue
            m = min(l, n - o)
            if m:
                yield from self._morceaux(self.hfs + debut * self.bloc + o, m)
            l -= m
            o = 0
            if not l:
                return
        if l:
            raise Erreur(T('installateur trop fragmenté : ce format n’est pas géré.', 'installer too fragmented: this format is not supported.'))

    def lire(self, o, l):
        return b''.join(self._lire(o, l))

    def prendre(self, info, chemin, avance):
        """télécharge un membre du .zip vers chemin ; un téléchargement interrompu reprend"""
        a, b = U('<HH', self.lire(info.header_offset, 30), 26)
        debut, part = info.header_offset + 30 + a + b, chemin + '.partiel'
        decomp = zlib.decompressobj(-15) if info.compress_type == 8 else None
        for essai in range(2):
            fait, crc = 0, 0
            d = decomp.copy() if decomp else None
            # partiel = octets tels qu'ils sont dans le .zip, contrôlés (et décompressés) à la fin
            if os.path.exists(part):
                fait = min(os.path.getsize(part), info.compress_size)
            with open(part, 'r+b' if fait else 'wb') as w:
                w.truncate(fait)
                w.seek(fait)
                avance(fait)
                for x in self._lire(debut + fait, info.compress_size - fait):
                    w.write(x)
                    avance(len(x))
            with open(part, 'rb') as r, open(chemin + '.n', 'wb') if d else io.BytesIO() as w:
                while True:
                    x = r.read(1 << 22)
                    y = (d.decompress(x) if x else d.flush()) if d else x
                    crc = zlib.crc32(y, crc)
                    if d:
                        w.write(y)
                    if not x:
                        break
            if crc == info.CRC:
                os.replace(chemin + '.n' if d else part, chemin)
                if d:
                    os.unlink(part)
                return
            os.unlink(part)
            avance(-info.compress_size)
        raise Erreur(T(f'{info.filename} : contenu abîmé, même après un nouvel essai.', f'{info.filename}: damaged content, even after a second try.'))


class _Vue(io.RawIOBase):
    def __init__(self, i):
        self.i, self.p = i, 0

    def readable(self):
        return True

    seekable = readable

    def seek(self, o, d=0):
        self.p = (0, self.p, self.i.taille)[d] + o
        return self.p

    def tell(self):
        return self.p

    def readinto(self, b):
        l = max(0, min(len(b), self.i.taille - self.p))
        b[:l] = self.i.lire(self.p, l) if l else b''
        self.p += l
        return l


# ---------------------------------------------------------------- pbzx et Apple Archive
class Pbzx:
    """suite de blocs xz, lue à n'importe quelle position"""

    def __init__(self, m, o=0):
        if m[o:o + 4] != b'pbzx':
            raise Erreur(T('conteneur pbzx attendu', 'pbzx container expected'))
        taille, = U('>Q', m, o + 4)
        self.m, self.blocs, self.debuts, self.n, self.garde = m, [], [], 0, (None, b'')
        o += 12
        while o + 16 <= len(m):
            u, l = U('>QQ', m, o)
            self.blocs.append((o + 16, l, u))
            self.debuts.append(self.n)
            self.n += u
            o += 16 + l
            if u < taille:
                break
        self.fin = o

    def bloc(self, i):
        g = self.garde
        if g[0] != i:
            o, l, u = self.blocs[i]
            b = self.m[o:o + l]
            b = lzma.decompress(b) if l < u else b
            if len(b) != u:
                raise Erreur(T('bloc pbzx abîmé', 'damaged pbzx block'))
            self.garde = g = (i, b)
        return g[1]

    def morceaux(self, a, l, ex=None):
        """les octets [a, a+l[ ; ex : décompresse plusieurs blocs à la fois"""
        i = bisect.bisect_right(self.debuts, a) - 1
        a -= self.debuts[i]
        while l:
            fin = min(i + 64, len(self.blocs)) if ex and l > 1 << 22 else i + 1
            for b in (ex.map(self.bloc, range(i, fin)) if fin > i + 1 else (self.bloc(i),)):
                b = b[a:a + l]
                a = 0
                l -= len(b)
                yield b
                if not l:
                    return
            i = fin

    def lire(self, a, l):
        return b''.join(self.morceaux(a, l))


def projeter(chemin):
    with open(chemin, 'rb') as f:
        return mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)


TAILLES = {'1': 1, '2': 2, '4': 4, '8': 8, 'A': 2, 'B': 4, 'C': 8, 'S': 8, 'T': 12, 'F': 4, 'G': 20, 'H': 32, 'I': 48, 'J': 64, '*': 0}


def archive(p):
    """entrées d'une Apple Archive : (champs, position du contenu, longueur)"""
    a = 0
    while a < p.n:
        magie, n = struct.unpack('<4sH', p.lire(a, 6))
        if magie not in (b'AA01', b'YAA1'):
            raise Erreur(T('Apple Archive attendue', 'Apple Archive expected'))
        h, q, e, blobs = p.lire(a, n), 6, {}, []
        while q < n:
            k, t = h[q:q + 3].decode(), chr(h[q + 3])
            q += 4
            if t == 'P':
                l, = U('<H', h, q)
                e[k] = h[q + 2:q + 2 + l].decode()
                q += 2 + l
                continue
            l = TAILLES[t]
            e[k] = int.from_bytes(h[q:q + min(l, 8)], 'little')
            if t in 'ABC':
                blobs.append((k, e[k]))
            q += l
        a, dat = a + n, (0, 0)
        for k, l in blobs:
            if k == 'DAT':
                dat = a, l
            a += l
        if e['PAT'].startswith('/') or '..' in e['PAT'].split('/'):
            raise Erreur(T(f'chemin refusé : {e["PAT"]}', f'path refused: {e["PAT"]}'))
        yield (e, *dat)


# ---------------------------------------------------------------- volume Système
INUTILES = re.compile(r'(Users|Volumes|private|cores|dev|System/Library/(KernelCollections|Kernels|Templates|Desktop Pictures|'
                      r'LinguisticData|Perl|Extensions/(?!IOHIDFamily\.kext(/|$))[^/]+))(/|$)')


def destination(p):
    """chemin dans la copie, ou None si ce fichier ne sert pas"""
    if p == MODELE or p.startswith(MODELE + '/'):
        return 'modele/' + p
    return None if not p or INUTILES.match(p) else 'systeme/' + p


def ecrire(chemin, morceaux, mode, date=None):
    os.makedirs(os.path.dirname(chemin), exist_ok=True)
    if os.path.lexists(chemin):
        os.unlink(chemin)
    with open(chemin, 'wb') as w:
        for b in morceaux:
            w.write(b)
    os.chmod(chemin, mode | 0o400)
    if date is not None:
        os.utime(chemin, (date, date))


_doubles = {}


def _preparer(doubles):
    global _doubles
    signal.signal(signal.SIGINT, signal.SIG_IGN)  # Ctrl-C : le programme principal arrête proprement les extractions
    _doubles = doubles


def extraire_payload(dossier, nom):
    """extrait un payload ; renvoie les dossiers et les liens, créés à la fin"""
    p, reste = Pbzx(projeter(f'{dossier}/{nom}')), []
    for e, a, l in archive(p):
        c, d, date = e['PAT'], destination(e['PAT']), e.get('MTM')
        date = date and date & 0xffffffffffffffff
        if e['TYP'] == 70:  # F
            vers = ([d] if d else []) + [x for x in map(destination, _doubles.get(c, ())) if x]
            if vers:
                ecrire(f'{dossier}/{vers[0]}', p.morceaux(a, l), e['MOD'], date)
            for x in vers[1:]:
                x = f'{dossier}/{x}'
                os.makedirs(os.path.dirname(x), exist_ok=True)
                if os.path.lexists(x):
                    os.unlink(x)
                shutil.copy2(f'{dossier}/{vers[0]}', x)
        elif d and e['TYP'] in (68, 76):  # D, L
            reste.append((d, e['MOD'], date, e.get('LNK')))
    with open(f'{dossier}/{nom}.n', 'w') as w:
        json.dump(reste, w)
    os.replace(f'{dossier}/{nom}.n', f'{dossier}/{nom}.fait')
    os.unlink(f'{dossier}/{nom}')


def systeme(inst, dossier, avance):
    z = inst.zip
    noms = sorted(n[len(PV2):] for n in z.namelist() if re.fullmatch(re.escape(PV2) + r'payload\.\d+', n))
    doubles, source = {}, None
    for l in z.read(PV2 + 'links.txt').decode().splitlines():
        if l[0] == '=':
            source = l[1:]
        else:
            doubles.setdefault(source, []).append(l[1:])
    manifeste = dossier + '/fixup.manifest'
    if not os.path.exists(manifeste):
        inst.prendre(z.getinfo(PV2 + 'fixup.manifest'), manifeste, lambda n: None)
    places = threading.Semaphore(8)  # pas plus de huit morceaux en attente sur le disque
    with ProcessPoolExecutor(min(6, os.cpu_count() or 1), initializer=_preparer, initargs=(doubles,)) as ex:
        taches = []
        try:
            for n in noms:
                info = z.getinfo(PV2 + n)
                if os.path.exists(f'{dossier}/{n}.fait'):
                    avance(info.compress_size)
                    continue
                places.acquire()
                for t in taches:
                    if t.done():
                        t.result()
                if os.path.exists(f'{dossier}/{n}'):
                    avance(info.compress_size)
                else:
                    inst.prendre(info, f'{dossier}/{n}', avance)
                t = ex.submit(extraire_payload, dossier, n)
                t.add_done_callback(lambda _: places.release())
                taches.append(t)
            avance.dire(T('  extraction des derniers morceaux…', '  extracting the last pieces…'))
            for t in as_completed(taches):
                t.result()
        except BaseException:
            ex.shutdown(wait=True, cancel_futures=True)
            raise

    # dossiers (droits et dates en dernier), liens, puis comparaison avec la liste d'Apple
    entrees, attendus = {}, set()
    for e, _, _ in archive(Pbzx(projeter(manifeste))):
        d = destination(e['PAT'])
        if d:
            attendus.add(d)
            if e['TYP'] == 68:
                entrees[d] = (e['MOD'], None, None)
    for n in noms:
        with open(f'{dossier}/{n}.fait') as f:
            entrees.update({d: (m, t, l) for d, m, t, l in json.load(f)})
    for d, (_, _, cible) in entrees.items():
        if cible is None:
            os.makedirs(f'{dossier}/{d}', exist_ok=True)
    for d, (_, _, cible) in entrees.items():
        if cible is not None and not os.path.lexists(f'{dossier}/{d}'):
            os.makedirs(os.path.dirname(f'{dossier}/{d}'), exist_ok=True)
            os.symlink(cible, f'{dossier}/{d}')
    for d, (mode, date, cible) in sorted(entrees.items(), reverse=True):
        if cible is None:
            os.chmod(f'{dossier}/{d}', mode | 0o700)
            if date is not None:
                os.utime(f'{dossier}/{d}', (date, date))
    manque = [d for d in attendus if not os.path.lexists(f'{dossier}/{d}')]
    if manque:
        raise Erreur(T(f'{len(manque)} fichiers manquent après l’extraction, dont {manque[0]}', f'{len(manque)} files are missing after extraction, including {manque[0]}'))


# ---------------------------------------------------------------- cryptex : APFS
class Apfs:
    """arborescence d'un volume APFS scellé ou non, en lecture seule"""

    def __init__(self, lire):
        self.lire = lire
        self.bs, = U('<I', lire(0, 4096), 36)
        sb = self.b(0)
        base, = U('<Q', sb, 112)
        for i in range(U('<I', sb, 104)[0] & 0x7fffffff):  # point de contrôle le plus récent
            x = self.b(base + i)
            if x[32:36] == b'NXSB' and U('<Q', x, 16) > U('<Q', sb, 16):
                sb = x
        v = self.b(self.omap(U('<Q', sb, 160)[0])[U('<Q', sb, 184)[0]])
        if v[32:36] != b'APSB':
            raise Erreur(T('volume APFS attendu', 'APFS volume expected'))
        om, scelle, racine = self.omap(U('<Q', v, 128)[0]), U('<Q', v, 56)[0] & 0x20, U('<Q', v, 136)[0]
        depart = om[racine]
        if scelle:  # les numéros des nœuds sont relatifs à la racine
            om = {k - racine: x for k, x in om.items()}
        self.inodes, self.attributs, self.etendues, self.dossiers = {}, {}, {}, {}
        for k, d in self.arbre(depart, om):
            h, = U('<Q', k)
            i, genre = h & ((1 << 60) - 1), h >> 60
            if genre == 3:
                self.inodes[i] = d
            elif genre == 4:
                self.attributs.setdefault(i, {})[k[10:10 + U('<H', k, 8)[0]].rstrip(b'\0').decode()] = d[4:]
            elif genre == 8:
                self.etendues.setdefault(i, []).append((U('<Q', k, 8)[0], U('<Q', d)[0] & (1 << 56) - 1, U('<Q', d, 8)[0] * self.bs))
            elif genre == 9:
                self.dossiers.setdefault(i, []).append((k[12:].rstrip(b'\0').decode(), U('<Q', d)[0]))
        if scelle:
            for k, d in self.arbre(U('<Q', v, 1032)[0]):
                i, o = U('<QQ', k)
                self.etendues.setdefault(i, []).append((o, U('<Q', d)[0] & (1 << 56) - 1, U('<Q', d, 8)[0] * self.bs))

    def b(self, n):
        return self.lire(n * self.bs, self.bs)

    def omap(self, n):  # clés triées par transaction : la dernière gagne
        return {U('<Q', k)[0]: U('<Q', d, 8)[0] for k, d in self.arbre(U('<Q', self.b(n), 48)[0])}

    def arbre(self, n, om=None):
        x = self.b(n)
        drapeaux, _, nb, to, tl = U('<HHIHH', x, 32)
        base, fin = 56 + to + tl, self.bs - (40 if drapeaux & 1 else 0)
        for i in range(nb):
            if drapeaux & 4:
                (ko, vo), kl, vl = U('<HH', x, 56 + to + 4 * i), 16, 16
            else:
                ko, kl, vo, vl = U('<4H', x, 56 + to + 8 * i)
            k, d = x[base + ko:base + ko + kl], x[fin - vo:fin - vo + vl]
            if drapeaux & 2:
                yield k, d
            else:
                c, = U('<Q', d)
                yield from self.arbre(om[c] if om else c, om)

    def parcourir(self, i=2, chemin=''):
        for nom, j in self.dossiers.get(i, ()):
            if nom in ('', '.', '..') or '/' in nom:
                raise Erreur(T(f'nom refusé : {nom}', f'name refused: {nom}'))
            yield chemin + nom, j
            yield from self.parcourir(j, f'{chemin}{nom}/')

    def taille(self, inode):
        for j in range(U('<H', inode, 92)[0]):
            if j == 0:
                p = 96 + 4 * U('<H', inode, 92)[0]
            genre, _, l = U('<BBH', inode, 96 + 4 * j)
            if genre == 8:
                return U('<Q', inode, p)[0]
            p += (l + 7) & ~7
        return 0


def extraire_cryptex(image, dossier):
    """RIDIFF10 : trois pbzx (contrôle, décalages, données). Le contrôle donne la taille de l'image, les emplacements de ses
    fichiers compressés, puis pour chacun sa taille réelle et ses emplacements. Les données sont ces fichiers, décompressés,
    suivis de tous les autres octets de l'image : de quoi relire son arborescence sans rien recompresser."""
    m = projeter(image)
    if m[:8] != b'RIDIFF10':
        raise Erreur(T('cryptex : format inattendu', 'cryptex: unexpected format'))
    controle = Pbzx(m, 62)
    donnees = Pbzx(m, Pbzx(m, controle.fin).fin)
    c = controle.lire(0, controle.n)
    total, _, ne, nf = U('<4Q', c, 32)
    places = [U('<QQ', c, 64 + 16 * i) for i in range(ne)]
    q, o, fichiers = 64 + 16 * ne, 0, {}
    for _ in range(nf):
        u, _, _, premier, _, _ = U('<5QB', c, q)
        fichiers[places[premier][0]] = o, u
        o += u
        q += 41 + 12 * -(-u // 65536)
    bruts, a = [], 0  # (position dans l'image, longueur, position dans les données)
    for p, l in sorted(places) + [(total, 0)]:
        if p > a:
            bruts.append((a, p - a, o))
            o += p - a
        a = p + l
    if q != len(c) or o != donnees.n:
        raise Erreur(T('cryptex : structure inattendue', 'cryptex: unexpected structure'))
    debuts = [b[0] for b in bruts]

    def brut(a, l):
        b = bruts[bisect.bisect_right(debuts, a) - 1]
        if a + l > b[0] + b[1]:
            raise Erreur(T('cryptex : lecture d’une zone compressée', 'cryptex: read inside a compressed area'))
        return donnees.lire(b[2] + a - b[0], l)

    v = Apfs(brut)

    def contenu(i, ex):
        x = v.attributs.get(i, {})
        comp = x.get('com.apple.decmpfs')
        if comp:
            genre, u = U('<IQ', comp, 4)
            if 'com.apple.ResourceFork' in x:
                o, t = fichiers[min(v.etendues[U('<Q', x['com.apple.ResourceFork'])[0]])[2]]
                if t == u:
                    return donnees.morceaux(o, u, ex)
            elif genre == 9 and len(comp) == 17 + u:
                return (comp[17:],)
            raise Erreur(T(f'cryptex : compression {genre} non gérée', f'cryptex: compression {genre} not supported'))
        taille = v.taille(v.inodes[i])
        return (brut(p, min(l, taille - o)) for o, l, p in sorted(v.etendues.get(U('<Q', v.inodes[i], 8)[0], ())) if o < taille)

    nb = 0
    with ThreadPoolExecutor(min(16, os.cpu_count() or 1)) as ex:
        dossiers = []
        for chemin, i in v.parcourir():
            mode, = U('<H', v.inodes[i], 80)
            date = U('<Q', v.inodes[i], 24)[0] // 10 ** 9
            nom = os.path.basename(chemin)
            cache = chemin.startswith('System/Library/dyld/') and nom.startswith('dyld_shared_cache_x86_64h')
            if nom.startswith('dyld_shared_cache') and not cache:
                continue
            vers = f'{dossier}/dyld-cache/{nom}' if cache else f'{dossier}/cryptex/{chemin}'
            if mode >> 12 == 4:
                os.makedirs(vers, exist_ok=True)
                dossiers.append((vers, mode & 0o7777, date))
            elif mode >> 12 == 10:
                os.makedirs(os.path.dirname(vers), exist_ok=True)
                if os.path.lexists(vers):
                    os.unlink(vers)
                os.symlink(v.attributs[i]['com.apple.fs.symlink'].rstrip(b'\0').decode(), vers)
            elif mode >> 12 == 8:
                ecrire(vers, contenu(i, ex), mode & 0o7777, date)
                nb += 1
        for d, mode, date in reversed(dossiers):
            os.chmod(d, mode | 0o700)
            os.utime(d, (date, date))
    if not os.path.exists(f'{dossier}/dyld-cache/dyld_shared_cache_x86_64h'):
        raise Erreur(T('cryptex : bibliothèques x86_64h absentes', 'cryptex: x86_64h libraries missing'))
    return nb


def cryptex(inst, dossier, avance):
    image, info = dossier + '/cryptex-system-x86_64', inst.zip.getinfo(PV2 + 'image_patches/cryptex-system-x86_64')
    if os.path.exists(image):
        avance(info.compress_size)
    else:
        inst.prendre(info, image, avance)
    avance.dire(T('  décompression des bibliothèques…', '  decompressing the libraries…'))
    extraire_cryptex(image, dossier)
    os.unlink(image)


# ---------------------------------------------------------------- programme
class Avance:
    def __init__(self, total):
        self.total, self.fait, self.vu, self.tty = total, 0, 0.0, sys.stdout.isatty()

    def __call__(self, n):
        self.fait += n
        if time.monotonic() - self.vu < (0.5 if self.tty else 30):
            return
        self.vu = time.monotonic()
        a, b, p = f'{self.fait / 1e9:.1f}', f'{self.total / 1e9:.1f}', 100 * self.fait // self.total
        t = T(f'  {a} Go sur {b} ({p} %)'.replace('.', ','), f'  {a} of {b} GB ({p}%)')
        print('\r' + t + '   ' if self.tty else t, end='' if self.tty else '\n', flush=True)

    def dire(self, t):
        print(('\r\x1b[K' if self.tty else '') + t, flush=True)


def main():
    if sys.argv[1:] == ['--disponible']:
        Distant(URL, 1).lire(0, 4)
        return
    if len(sys.argv) < 2 or sys.argv[1].startswith('-'):
        raise SystemExit(__doc__)
    dossier, parties = os.path.abspath(sys.argv[1]), [p for p in ('cryptex', 'systeme') if p in (sys.argv[2:] or ('cryptex', 'systeme'))]
    # extraction déjà mise en place par installer.sh (dossier absent) : ses marques ne valent plus rien
    for p, d in (('systeme', 'systeme'), ('cryptex', 'cryptex'), ('cryptex', 'dyld-cache')):
        if not os.path.isdir(f'{dossier}/{d}'):
            for f in [f'{p}.fini'] + ([f for f in os.listdir(dossier) if f.endswith('.fait')] if p == 'systeme' and os.path.isdir(dossier) else []):
                if os.path.exists(f'{dossier}/{f}'):
                    os.unlink(f'{dossier}/{f}')
    reste = [p for p in parties if not os.path.exists(f'{dossier}/{p}.fini')]
    if not reste:
        return
    os.makedirs(dossier, exist_ok=True)
    inst = Installateur(URL)
    total = sum(i.compress_size for i in inst.zip.infolist()
                if 'systeme' in reste and re.fullmatch(re.escape(PV2) + r'payload\.\d+', i.filename)
                or 'cryptex' in reste and i.filename == PV2 + 'image_patches/cryptex-system-x86_64')
    avance = Avance(total)
    for p in reste:
        {'systeme': systeme, 'cryptex': cryptex}[p](inst, dossier, avance)
        open(f'{dossier}/{p}.fini', 'w').close()


if __name__ == '__main__':
    try:
        main()
    except Erreur as e:
        print(f'\n{e}', file=sys.stderr)
        sys.exit(1)
    except KeyboardInterrupt:
        print(T('\nInterrompu. Relance le script : il reprendra.', '\nInterrupted. Run the script again: it will resume.'), file=sys.stderr)
        sys.exit(130)
    except OSError as e:
        print(f'\n{e.strerror or e} {e.filename or ""}', file=sys.stderr)
        sys.exit(1)
