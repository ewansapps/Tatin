"""Installation d'applications macOS depuis un .dmg, .pkg, .zip, .tar.* ou un dossier .app."""
import lzma, os, plistlib, shutil, struct, subprocess
from pathlib import Path
from catalogue import INSTALLEES, ouvrir
from langue import T

X86_64, ARM64 = 0x01000007, 0x0100000c
VERSION_MACOS = 26
EXTENSIONS = ('.dmg', '.zip', '.pkg', '.mpkg', '.app', '.tar', '.tgz', '.gz', '.xz', '.bz2', '.tbz', '.txz')


class Refus(Exception):
    """Message destiné à l'utilisateur."""


def lancer(*cmd, **k):
    return subprocess.run([str(c) for c in cmd], stdin=subprocess.DEVNULL, capture_output=True, text=True, errors='replace', **k)


def architectures(f):
    """Architectures d'un binaire Mach-O (ensemble vide : pas un binaire)."""
    try:
        with open(f, 'rb') as h:
            d = h.read(4096)
    except OSError:
        return set()
    if len(d) < 8:
        return set()
    m = struct.unpack('>I', d[:4])[0]
    if m in (0xcafebabe, 0xcafebabf):
        n, pas = struct.unpack('>I', d[4:8])[0], 20 if m == 0xcafebabe else 32
        return {struct.unpack('>I', d[8 + i * pas:12 + i * pas])[0] for i in range(n) if 12 + i * pas <= len(d)} if n < 20 else set()
    return {struct.unpack('<I', d[4:8])[0]} if m in (0xcffaedfe, 0xcefaedfe) else set()


def extraire_7z(f, dest):
    r = lancer('7z', 'x', '-y', '-snld', f'-o{dest}', f)
    if 'Wrong password' in r.stdout + r.stderr or 'Encrypted' in r.stderr:
        raise Refus(T('Cette image disque est protégée par un mot de passe.', 'This disk image is protected by a password.'))
    # le raccourci vers /Applications est refusé par 7z : sans importance
    graves = [l for l in r.stderr.splitlines() if l.startswith('ERROR') and 'link' not in l.lower()]
    if graves:
        raise Refus(T('Cette image disque est illisible ou abîmée. Essaie de la télécharger à nouveau.', 'This disk image is unreadable or damaged. Try downloading it again.'))
    return r


def extraire_dmg(f, dest):
    r = extraire_7z(f, dest)
    if chercher(dest):
        return
    for n, partie in enumerate(p for p in list(dest.rglob('*')) if p.is_file() and p.suffix.lower() in ('.hfs', '.hfsx', '.apfs', '.img')):
        extraire_7z(partie, dest / f'partie{n}')
        partie.unlink()
    if r.returncode and not any(dest.rglob('*')):
        raise Refus(T('Image disque illisible (format inconnu ou fichier abîmé).', 'Unreadable disk image (unknown format or damaged file).'))


def depbzx(src, dest):
    """Contenu « pbzx » des paquets d'Apple : suite de blocs xz."""
    with open(src, 'rb') as e, open(dest, 'wb') as s:
        e.read(12)
        while len(t := e.read(16)) == 16:
            brut, n = struct.unpack('>QQ', t)
            b = e.read(n)
            s.write(lzma.decompress(b) if b[:6] == b'\xfd7zXZ\0' else b)


def extraire_pkg(f, dest):
    brut = dest / 'paquet'
    brut.mkdir()
    r = lancer('bsdtar', '-xf', f, '-C', brut)
    charges = [p for p in brut.rglob('Payload') if p.is_file()]
    if not charges:
        raise Refus(T('Ce paquet ne contient aucune application.', 'This package doesn’t contain any apps.') if not r.returncode else T('Paquet illisible.', 'Unreadable package.'))
    for n, p in enumerate(charges):
        tete = open(p, 'rb').read(4)
        if tete == b'pbzx':
            depbzx(p, p.with_name('Payload.cpio'))
            p = p.with_name('Payload.cpio')
        lieu = '.'
        try:
            import xml.etree.ElementTree as ET
            lieu = (ET.parse(p.parent / 'PackageInfo').getroot().get('install-location') or '/').strip('/') or '.'
        except Exception:
            pass
        o = (dest / f'contenu{n}' / lieu).resolve()
        if not o.is_relative_to(dest.resolve()):
            raise Refus(T('Paquet refusé : emplacement d’installation anormal.', 'Package refused: abnormal installation location.'))
        o.mkdir(parents=True, exist_ok=True)
        lancer('bsdtar', '-xf', p, '-C', o)
    shutil.rmtree(brut)


def chercher(d):
    """Applications les plus extérieures d'un dossier."""
    trouve = []
    for racine, dossiers, _ in os.walk(d):
        dossiers[:] = sorted(x for x in dossiers if x != '__MACOSX' and not os.path.islink(os.path.join(racine, x)))
        for x in list(dossiers):
            if x.endswith('.app') and os.path.isfile(os.path.join(racine, x, 'Contents/Info.plist')):
                trouve.append(Path(racine, x))
                dossiers.remove(x)
    return trouve


def verifier(chemin):
    """Renvoie l'App si elle peut fonctionner ici, lève Refus sinon."""
    try:
        app = ouvrir(chemin)
    except Exception:
        raise Refus(T(f'« {chemin.name} » n’est pas une application macOS complète.', f'“{chemin.name}” isn’t a complete macOS app.'))
    exe = app.info.get('CFBundleExecutable') or chemin.stem
    binaire = chemin / 'Contents/MacOS' / str(exe)
    archs = architectures(binaire)
    if archs and X86_64 not in archs:
        raise Refus(T(f'« {app.nom} » n’existe que pour les Mac Apple Silicon (M1 et suivants). Cherche une version « Intel » ou « Universal ».', f'“{app.nom}” only runs on Apple silicon Macs (M1 and later). Look for an “Intel” or “Universal” version.')
                    if ARM64 in archs else T(f'« {app.nom} » est prévue pour un processeur trop ancien.', f'“{app.nom}” was made for a processor that is too old.'))
    if not binaire.is_file():
        raise Refus(T(f'« {app.nom} » est incomplète : son programme principal est introuvable.', f'“{app.nom}” is incomplete: its main program is missing.'))
    mini = str(app.info.get('LSMinimumSystemVersion') or '0').split('.')[0]
    if mini.isdigit() and int(mini) > VERSION_MACOS:
        raise Refus(T(f'« {app.nom} » demande macOS {mini}, plus récent que celui-ci ({VERSION_MACOS}).', f'“{app.nom}” requires macOS {mini}, newer than this one ({VERSION_MACOS}).'))
    return app


def preparer(source, tmp):
    """Extrait `source` dans `tmp` ; renvoie ([App utilisables], [messages de refus])."""
    source, tmp = Path(source), Path(tmp)
    nom = source.name.lower()
    if source.is_dir():
        apps = [source] if (source / 'Contents/Info.plist').is_file() else chercher(source)
    else:
        if nom.endswith('.dmg'):
            extraire_dmg(source, tmp)
        elif nom.endswith(('.pkg', '.mpkg')):
            extraire_pkg(source, tmp)
        elif nom.endswith(EXTENSIONS):
            r = lancer('bsdtar', '-xf', source, '-C', tmp)
            if r.returncode and not chercher(tmp):
                raise Refus(T('Cette archive est illisible ou abîmée. Essaie de la télécharger à nouveau.', 'This archive is unreadable or damaged. Try downloading it again.'))
        else:
            raise Refus(T('Format non reconnu. Formats acceptés : .dmg, .pkg, .zip, .tar et dossiers .app.', 'Unknown format. Accepted formats: .dmg, .pkg, .zip, .tar and .app folders.'))
        apps = chercher(tmp)
        if not apps: # une image disque ou un paquet peut en cacher un autre
            for dedans in [p for p in tmp.rglob('*') if p.suffix.lower() in ('.pkg', '.dmg') and p.is_file()][:3]:
                d = tmp / ('dedans-' + dedans.stem)
                d.mkdir()
                (extraire_dmg if dedans.suffix.lower() == '.dmg' else extraire_pkg)(dedans, d)
                apps += chercher(d)
    if not apps:
        raise Refus(T('Aucune application trouvée dans ce fichier.', 'No apps found in this file.'))
    bonnes, refus = [], []
    for a in apps:
        try:
            bonnes.append(verifier(a))
        except Refus as e:
            refus.append(str(e))
    return bonnes, refus


def installer(app):
    """Copie l'application dans /Applications de macOS (remplace une version précédente)."""
    INSTALLEES.mkdir(parents=True, exist_ok=True)
    final = INSTALLEES / app.chemin.name
    neuf, vieux = INSTALLEES / f'.{final.name}.neuf', INSTALLEES / f'.{final.name}.vieux'
    for d in (neuf, vieux):
        shutil.rmtree(d, ignore_errors=True)
    r = lancer('cp', '-a', '--reflink=auto', app.chemin, neuf)
    if r.returncode:
        shutil.rmtree(neuf, ignore_errors=True)
        raise Refus(T('Copie impossible : ', 'Copy failed: ') + (r.stderr.splitlines() or [T('erreur inconnue', 'unknown error')])[-1])
    for racine, dossiers, fichiers in os.walk(neuf):
        os.chmod(racine, os.stat(racine).st_mode | 0o755)
        for f in fichiers:
            p = os.path.join(racine, f)
            if not os.path.islink(p): # certains extracteurs perdent le droit d'exécution
                m = os.stat(p).st_mode | 0o644
                if architectures(p) or os.path.basename(racine) == 'MacOS':
                    m |= 0o111
                os.chmod(p, m)
    if final.exists():
        final.rename(vieux)
    neuf.rename(final)
    shutil.rmtree(vieux, ignore_errors=True)
    return ouvrir(final)
