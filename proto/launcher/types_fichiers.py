"""Types de fichiers (MIME) qu'une application macOS sait ouvrir, d'après son Info.plist, pour « Ouvrir avec » de Linux."""
import functools, json, os, plistlib, shutil, subprocess, sys, tempfile
from pathlib import Path
from langue import T

TOUS = 'application/octet-stream'                                   # « n'importe quel fichier »
GENERIQUES = {'public.data', 'public.item', 'public.content', 'public.composite-content'}
# extensions qui désignent autre chose sous Linux
COLLISIONS = {'smf': 'audio/midi', 'otf': 'font/otf', 'ttf': 'font/ttf', 'ttc': 'font/collection', 'otc': 'font/collection',
              'exs': None, 'bundle': None, 'scn': None, 'theme': None}
IGNORES = ('inode/', 'x-scheme-handler/', 'x-content/', 'multipart/', 'message/external', 'application/x-xar')
BUREAUTIQUE = {'application/msword', 'application/rtf', 'application/vnd.oasis.opendocument.text',
               'application/vnd.openxmlformats-officedocument.wordprocessingml.document'}


def liste(v):
    return [] if v is None else v if isinstance(v, list) else [v]


@functools.cache
def mime_linux():
    """(extension -> type MIME, types connus) de la base de Linux (shared-mime-info)."""
    ext, connus = {}, set()
    for d in (Path.home() / '.local/share/mime', Path('/usr/share/mime')):
        try:
            for l in sorted((d / 'globs2').read_text(errors='replace').splitlines(), key=lambda l: -int(l.split(':')[0]) if l[:1].isdigit() else 0):
                if l[:1].isdigit():
                    _, m, g = l.split(':')[:3]
                    if g.startswith('*.') and not any(c in g[2:] for c in '*?['):
                        ext.setdefault(g[2:].lower(), m)
            connus |= set((d / 'types').read_text().split())
        except OSError:
            continue
    return ext, connus


@functools.cache
def mime_alias():
    r = {}
    try:
        for l in Path('/usr/share/mime/aliases').read_text().splitlines():
            a, _, b = l.partition(' ')
            r[a] = b
    except OSError:
        pass
    return r


@functools.cache
def parents_mime():
    r = {}
    try:
        for l in Path('/usr/share/mime/subclasses').read_text().splitlines():
            a, _, b = l.partition(' ')
            r.setdefault(a, set()).add(b)
    except OSError:
        pass
    return r


def ancetres(m):
    r, pile = set(), [m]
    while pile:
        x = pile.pop()
        p = parents_mime().get(x, set()) | ({'text/plain'} if x.startswith('text/') else set())
        pile += p - r
        r |= p
    return r - {m}


def a_declarer(mimes):
    """Types à écrire dans l'entrée de menu : sans ceux que couvre déjà un type parent, ni « n'importe quel fichier »
    (une application y gagnerait le double-clic sur tous les fichiers inconnus). Une application qui dit ouvrir tout
    (Hex Fiend, CotEditor) n'est proposée que pour les textes, pas pour chaque photo ou archive."""
    s = set(mimes) - {TOUS}
    if TOUS in mimes:
        s = {m for m in s if m in BUREAUTIQUE or 'text/plain' in ancetres(m) | {m}}
    return sorted(m for m in s if not ancetres(m) & s)


def uti(info):
    return [(d['UTTypeIdentifier'], liste(d.get('UTTypeConformsTo')), d.get('UTTypeTagSpecification') or {})
            for c in ('UTExportedTypeDeclarations', 'UTImportedTypeDeclarations') for d in info.get(c, []) if d.get('UTTypeIdentifier')]


@functools.cache
def uti_systeme(systeme):
    try:
        return uti(plistlib.loads((Path(systeme) / 'System/Library/CoreServices/CoreTypes.bundle/Contents/Info.plist').read_bytes()))
    except Exception:
        return []


def types(info, systeme):
    """Types MIME, triés ; une application sans document renvoie []."""
    ext, connus = mime_linux()
    table, enfants, conformes = {}, {}, {}
    for nom, parents, tags in uti_systeme(str(systeme)) + uti(info):
        table.setdefault(nom, []).append(tags)
        conformes.setdefault(nom, set()).update(parents)
        for p in parents:
            enfants.setdefault(p, set()).add(nom)
    r = set()

    def est_texte(u, vu=()):
        return u == 'public.text' or any(est_texte(p, (*vu, u)) for p in conformes.get(u, ()) if p not in vu)

    def ajoute_ext(e, texte=True):
        e = str(e).lower()
        m = COLLISIONS.get(e, ext.get(e))
        if e in ('*', '****'):
            r.add(TOUS)
        elif m and (texte or not m.startswith('text/')):
            r.add(m)

    vus, pile = set(), []
    for d in info.get('CFBundleDocumentTypes', []):
        if d.get('CFBundleTypeRole') == 'None':
            continue
        u = liste(d.get('LSItemContentTypes'))
        if u:
            pile += u
        else:
            for e in liste(d.get('CFBundleTypeExtensions')):
                ajoute_ext(e)
            r |= {m for m in liste(d.get('CFBundleTypeMIMETypes')) if '/' in m}
    while pile:
        u = pile.pop()
        if u in vus:
            continue
        vus.add(u)
        if u in GENERIQUES:
            r.add(TOUS)
            continue
        for tags in table.get(u, []):
            m = {mime_alias().get(str(m), str(m)) for m in liste(tags.get('public.mime-type'))} & connus
            r |= m
            for e in [] if m else liste(tags.get('public.filename-extension')):
                ajoute_ext(e, est_texte(u))
        pile += enfants.get(u, ())
    r = {mime_alias().get(m, m) for m in r}
    return sorted(m for m in r if m in connus and not m.startswith(IGNORES))


def resume(mimes):
    """Quelques mots pour l'utilisateur."""
    if TOUS in mimes:
        return T('Textes (et tout autre fichier, depuis l’application)', 'Text (and any other file, from the app itself)')
    s = set(mimes)
    mots = [n for n, t in (('PDF', lambda m: m == 'application/pdf'), (T('images', 'images'), lambda m: m.startswith('image/')), (T('sons', 'sounds'), lambda m: m.startswith('audio/')),
                           (T('vidéos', 'videos'), lambda m: m.startswith('video/')), (T('pages web', 'web pages'), lambda m: m in ('text/html', 'application/xhtml+xml')),
                           (T('agendas', 'calendars'), lambda m: m == 'text/calendar'), (T('fiches de contact', 'contact cards'), lambda m: m == 'text/vcard'),
                           (T('textes', 'text'), lambda m: m.startswith('text/') and m not in ('text/html', 'text/calendar', 'text/vcard', 'text/x-ldif')), (T('polices', 'fonts'), lambda m: m.startswith('font/')),
                           (T('livres', 'books'), lambda m: 'epub' in m)) if any(t(m) for m in s)]
    if not mots:
        return T(f'{len(s)} type{"s" if len(s) > 1 else ""} de fichier', f'{len(s)} file type{"s" if len(s) > 1 else ""}')
    return (', '.join(mots)[:1].upper() if mots[0] != 'PDF' else 'P') + ', '.join(mots)[1:]


# ---- applications par défaut
#
# Les entrées du dossier personnel passent avant celles du système : sans précaution, une application macOS deviendrait
# l'application par défaut de tout type sans choix explicite. On demande donc à Gio, dans un dossier provisoire sans nos
# entrées, quelle application s'ouvrirait, et on l'écrit dans mimeapps.list. Un choix explicite de l'utilisateur pour
# une application macOS est respecté. Dans des processus à part : Gio garde en mémoire l'état des entrées.
_LIRE = """
import json, sys
from gi.repository import Gio
print(json.dumps({m: d.get_id() for m in sys.stdin.read().split() if (d := Gio.AppInfo.get_default_for_type(m, False))}))
"""
_ECRIRE = """
import json, sys
from gi.repository import Gio, GioUnix
for m, i in json.load(sys.stdin).items():
    a = GioUnix.DesktopAppInfo.new(i)
    if a and a.set_as_default_for_type(m):
        print(m, i)
"""


def _python(code, entree, **env):
    return subprocess.run([sys.executable, '-c', code], input=entree, capture_output=True, text=True, env={**os.environ, **env}).stdout


def _choix_macos():
    """Types pour lesquels l'utilisateur a lui-même choisi une application macOS."""
    r, section = set(), ''
    try:
        for l in (Path(os.environ.get('XDG_CONFIG_HOME') or Path.home() / '.config') / 'mimeapps.list').read_text().splitlines():
            if l.startswith('['):
                section = l.strip()
            elif section == '[Default Applications]' and l.partition('=')[2].strip().startswith('openmac-'):
                r.add(l.partition('=')[0].strip())
    except OSError:
        pass
    return r


def proteger_defauts(entrees):
    """À appeler après toute modification du dossier d'entrées de menu ; renvoie {type: application conservée}."""
    mimes = set()
    for f in entrees.glob('openmac-*.desktop'):
        for l in f.read_text(errors='replace').splitlines():
            if l.startswith('MimeType='):
                mimes |= set(filter(None, l[9:].split(';')))
    mimes -= _choix_macos()
    if not mimes:
        return {}
    reglages = Path(os.environ.get('XDG_CONFIG_HOME') or Path.home() / '.config') / 'mimeapps.list'
    sauve = reglages.with_name('mimeapps.list.avant-openmac')
    if reglages.exists() and not sauve.exists():
        shutil.copy2(reglages, sauve)
    texte = '\n'.join(sorted(mimes))
    avec = json.loads(_python(_LIRE, texte) or '{}')
    pris = [m for m, i in avec.items() if i.startswith('openmac-')]
    if not pris:
        return {}
    with tempfile.TemporaryDirectory(prefix='openmac-mime-') as t:
        d = Path(t) / 'applications'
        d.mkdir()
        for f in entrees.iterdir():
            if not f.name.startswith('openmac-') and f.name != 'mimeinfo.cache':
                (d / f.name).symlink_to(f)
        subprocess.run(['update-desktop-database', '-q', str(d)], check=False, capture_output=True)
        sans = json.loads(_python(_LIRE, '\n'.join(pris), XDG_DATA_HOME=t) or '{}')
    return dict(l.split(' ', 1) for l in _python(_ECRIRE, json.dumps(sans)).splitlines()) if sans else {}
