#!/usr/bin/env python3
"""Chemins macOS de fichiers de Linux, séparés par des octets nuls (pour tools/app.sh --fichiers).

Le dossier personnel de Linux est visible dans macOS sous /Users/mac/Linux, sans ses éléments cachés. Un fichier placé
ailleurs (NAS, clé USB, archive, dossier caché) est copié dans les Téléchargements de macOS ; les messages pour
l'utilisateur vont sur la sortie d'erreur, un par ligne.

« --glisser » (appelé par fenetres/pont.c) : lit une liste text/uri-list sur l'entrée et écrit des éléments finis par un
octet nul : F chemin macOS, U autre adresse, C copie faite (à effacer si le dépôt n'a pas lieu), M message.

« --sortir » : l'inverse. Lit ces éléments F et U, ainsi que I (chemin Linux d'une image sans fichier), et écrit une liste
text/uri-list de chemins Linux."""
import os, shutil, signal, sys, time
from pathlib import Path
from urllib.parse import quote, unquote_to_bytes, urlsplit
sys.path.insert(0, str(Path(__file__).resolve().parent.parent / 'launcher'))
from langue import T

MAISON = Path(os.environ.get('OPENMAC_DOSSIER_MAISON') or Path(__file__).resolve().parents[2] / 'apple-binaries/donnees/maison')
MAX = 2 << 30


def dire(t):
    print(t.replace('\n', ' '), file=sys.stderr)


def visible(f, linux):
    """Chemin macOS si le fichier est visible de macOS, sinon None."""
    if f.is_relative_to(MAISON):
        return f'/Users/mac/{f.relative_to(MAISON)}'
    if linux and f.is_relative_to(linux) and f != linux and not f.relative_to(linux).parts[0].startswith('.'):
        return f'/Users/mac/Linux/{f.relative_to(linux)}'


def copier(f):
    """(copie, faite à l'instant)"""
    d = MAISON / 'Downloads'
    d.mkdir(parents=True, exist_ok=True)
    s, n = f.stat(), 1
    c = d / f.name
    while c.exists():
        t = c.stat()
        if t.st_size == s.st_size and int(t.st_mtime) == int(s.st_mtime):
            return c, False  # déjà copié, pas modifié depuis
        n += 1
        c = d / f'{f.stem} ({n}){f.suffix}'
    if s.st_size > min(MAX, shutil.disk_usage(d).free - (1 << 30)):
        raise OSError(T('il est trop gros pour être copié', 'it is too big to be copied'))
    try:
        shutil.copy2(f, c)
    except BaseException:
        c.unlink(missing_ok=True)
        raise
    return c, True


def dossier_linux():
    try:
        return Path(Path('/tmp/openmac-session/linux').read_text()).resolve()
    except OSError:
        return None


def glisser(texte):
    def sortir(lettre, valeur):
        sys.stdout.buffer.write(lettre + os.fsencode(valeur) + b'\0')
        sys.stdout.buffer.flush()

    linux = dossier_linux()
    for u in texte.decode('utf-8', 'surrogateescape').replace('\0', '').splitlines():
        u = u.strip()
        if not u or u.startswith('#'):
            continue
        if not u.lower().startswith('file:'):
            if '://' in u:
                sortir(b'U', u)
            continue
        f = Path(os.fsdecode(unquote_to_bytes(urlsplit(u).path)))
        try:
            f = f.resolve(strict=True)
            m = visible(f, linux)
            if not m:
                if f.is_dir():
                    raise OSError(T('ce dossier n’est pas visible depuis macOS', 'this folder isn’t visible from macOS'))
                c, neuve = copier(f)
                if neuve:
                    sortir(b'C', c)
                m = visible(c, linux)
                sortir(b'M', T(f'« {f.name} » est en dehors de ton dossier personnel : une copie est utilisée, dans les Téléchargements de macOS.', f'“{f.name}” is outside your home folder: a copy is used, in the macOS Downloads folder.'))
            sortir(b'F', m)
        except FileNotFoundError:
            sortir(b'M', T(f'« {f.name} » est introuvable.', f'“{f.name}” was not found.'))
        except OSError as e:
            sortir(b'M', T(f'« {f.name} » ne peut pas être déposé dans macOS : {e.strerror or e}', f'“{f.name}” can’t be dropped into macOS: {e.strerror or e}'))


def sortir(elements):
    """Glissement de macOS vers Linux : chemins macOS -> adresses Linux."""
    linux, cache, n = dossier_linux(), MAISON / 'Library/Caches/org.openmac.glisse', 0
    try:
        for v in cache.iterdir():  # fichiers promis et images des jours passés
            if time.time() - v.stat().st_mtime > 86400:
                shutil.rmtree(v, ignore_errors=True)
    except OSError:
        pass
    for e in elements.split(b'\0'):
        lettre, v = e[:1], os.fsdecode(e[1:])
        if lettre == b'U':
            u = v
        elif lettre == b'I':
            d = cache / f'image-{os.getpid()}-{int(time.time())}'
            d.mkdir(parents=True, exist_ok=True)
            u = 'file://' + quote(os.fsencode(shutil.copy(v, d / 'Image.png')))
        elif lettre == b'F':
            p = os.path.normpath(v)
            for mac, ici in (('/Users/mac/Linux', linux), ('/Users/mac', MAISON), ('/Applications', Path(__file__).resolve().parents[2] / 'apple-binaries/rootfs/Applications')):
                if ici and (p == mac or p.startswith(mac + '/')):
                    u = 'file://' + quote(os.fsencode(str(ici) + p[len(mac):]))
                    break
            else:
                continue
        else:
            continue
        sys.stdout.buffer.write(u.encode('utf-8', 'surrogateescape') + b'\r\n')


def main(args):
    if args == ['--sortir']:
        return sortir(sys.stdin.buffer.read())
    if args == ['--glisser']:
        signal.signal(signal.SIGTERM, lambda *_: sys.exit(1))  # dépôt abandonné : copie commencée effacée
        return glisser(sys.stdin.buffer.read())
    linux = dossier_linux()
    for a in args:
        try:
            f = Path(a).resolve(strict=True)
            m = visible(f, linux)
            if not m:
                if f.is_dir():
                    raise OSError(T('ce dossier n’est pas visible depuis macOS', 'this folder isn’t visible from macOS'))
                m = visible(copier(f)[0], linux)
                dire(T(f'« {f.name} » est en dehors de ton dossier personnel : une copie est ouverte, dans les Téléchargements de macOS. L’original ne sera pas modifié.', f'“{f.name}” is outside your home folder: a copy was opened, in the macOS Downloads folder. The original won’t be changed.'))
            sys.stdout.buffer.write(os.fsencode(m) + b'\0')
        except FileNotFoundError:
            dire(T(f'« {Path(a).name} » est introuvable.', f'“{Path(a).name}” was not found.'))
        except OSError as e:
            dire(T(f'« {Path(a).name} » ne peut pas s’ouvrir dans macOS : {e.strerror or e}', f'“{Path(a).name}” can’t be opened in macOS: {e.strerror or e}'))


if __name__ == '__main__':
    main(sys.argv[1:])
