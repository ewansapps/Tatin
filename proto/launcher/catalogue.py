"""Applications macOS installées, leurs noms et icônes, et leur présence dans le menu d'applications de Linux."""
import functools, io, os, plistlib, struct, subprocess
from dataclasses import dataclass
from pathlib import Path
from PIL import Image
import types_fichiers
from langue import FR, T

PROTO = Path(__file__).resolve().parent.parent
BIN = PROTO.parent / 'apple-binaries'
INSTALLEES = BIN / 'rootfs/Applications'          # /Applications de macOS
DOSSIERS = (INSTALLEES, BIN / 'donnees/maison/Applications', BIN / 'system/System/Applications', BIN / 'system/System/Applications/Utilities')
PARTAGE = Path(os.environ.get('XDG_DATA_HOME') or Path.home() / '.local/share')
CACHE = Path(os.environ.get('XDG_CACHE_HOME') or Path.home() / '.cache') / 'openmac/icones'
ENTREES, ICONES = PARTAGE / 'applications', PARTAGE / 'icons/hicolor'
TAILLES = (48, 128, 256)
LAUNCHER = 'org.openmac.Launcher'

# revue du 15 décembre 2026 (README)
DEFAUTS = {**dict.fromkeys(('Books', 'Podcasts', 'VoiceMemos', 'Phone', 'Audio MIDI Setup', 'Screenshot',
                            'System Information', 'Image Playground'), T('Plante au démarrage pour l’instant', 'Crashes at startup for now')),
           **dict.fromkeys(('Siri', 'FaceTime', 'Bluetooth File Exchange', 'Time Machine'), T('N’ouvre aucune fenêtre pour l’instant', 'Doesn’t open any window for now')),
           **dict.fromkeys(('Apps', 'Mission Control', 'Migration Assistant', 'Boot Camp Assistant'), T('N’a pas de sens en dehors d’un vrai Mac', 'Makes no sense outside a real Mac'))}
GENRES = {'music': 'AudioVideo;Audio', 'video': 'AudioVideo;Video', 'photography': 'Graphics', 'games': 'Game', 'board-games': 'Game;BoardGame',
          'developer-tools': 'Development', 'education': 'Education', 'productivity': 'Office', 'reference': 'Office;Dictionary',
          'social-networking': 'Network;InstantMessaging', 'news': 'Network;News', 'utilities': 'Utility', 'travel': 'Utility;Maps'}


@dataclass
class App:
    chemin: Path
    ident: str
    nom: str
    info: dict

    @property
    def cle(self): return 'openmac-' + self.ident
    @property
    def entree(self): return ENTREES / f'{self.cle}.desktop'
    def _entree_a(self, motif):
        try:
            return any(l.startswith(motif) for l in self.entree.read_text(errors='replace').splitlines())
        except OSError:
            return False
    @property
    def dans_menu(self): return self.entree.exists() and not self._entree_a('NoDisplay=true')
    @property
    def ouvre_avec(self): return self._entree_a('MimeType=')
    @functools.cached_property
    def types(self): return types_fichiers.types(self.info, BIN / 'system')
    @property
    def installee(self): return self.chemin.parent == INSTALLEES
    @property
    def chemin_mac(self):
        for d, m in ((INSTALLEES, '/Applications'), (BIN / 'donnees/maison', '/Users/mac'), (BIN / 'system', '')):
            if self.chemin.is_relative_to(d):
                return f'{m}/{self.chemin.relative_to(d)}'
    @property
    def defaut(self): return None if self.installee else DEFAUTS.get(self.chemin.stem)
    @property
    def version(self): return str(self.info.get('CFBundleShortVersionString') or self.info.get('CFBundleVersion') or '')

    def icone(self):
        """PNG 256x256 en cache (None si l'application n'a pas d'icône lisible)."""
        i = str(self.info.get('CFBundleIconFile') or self.info.get('CFBundleIconName') or 'AppIcon')
        source = self.chemin / 'Contents/Resources' / (i if i.endswith('.icns') else i + '.icns')
        cache = CACHE / f'{self.ident.replace("/", "_")}.png'
        try:
            if not cache.exists() or cache.stat().st_mtime < source.lstat().st_ctime:
                CACHE.mkdir(parents=True, exist_ok=True)
                image_icns(source).resize((256, 256), Image.LANCZOS).save(cache)
            return cache
        except Exception:
            return None

    def regler(self, menu=None, ouvre=None):
        """Présence dans le menu de Linux et dans « Ouvrir avec » (None : inchangé). Une application seulement dans
        « Ouvrir avec », ou nulle part, a une entrée marquée NoDisplay : invisible dans les menus, elle donne aux docks et
        barres des tâches le nom et l'icône de ses fenêtres. Une application ajoutée au menu ouvre aussi ses fichiers."""
        if menu and not self.dans_menu and ouvre is None:
            ouvre = True
        menu, ouvre = self.dans_menu if menu is None else menu, self.ouvre_avec if ouvre is None else ouvre
        mimes = types_fichiers.a_declarer(self.types) if ouvre else []
        ENTREES.mkdir(parents=True, exist_ok=True)
        source = self.icone()
        if source:
            image = Image.open(source)
            for t in TAILLES:
                o = ICONES / f'{t}x{t}/apps/{self.cle}.png'
                o.parent.mkdir(parents=True, exist_ok=True)
                image.resize((t, t), Image.LANCZOS).save(o)
        genre = GENRES.get((self.info.get('LSApplicationCategoryType') or '').rpartition('.')[2], 'Utility')
        icone = self.cle if source else 'application-x-executable'
        lance = guillemets(PROTO / 'tools/app.sh')
        self.entree.write_text(f'''[Desktop Entry]
Type=Application
Name={ligne(nom_affiche(self.chemin, self.info, 'en'))} (macOS)
Name[fr]={ligne(nom_affiche(self.chemin, self.info, 'fr'))} (macOS)
GenericName=macOS App
GenericName[fr]=Application macOS
Keywords=macOS;Apple;{ligne(self.chemin.stem).replace(";", " ")};
Exec=env ICONE={icone} {lance} --fichiers {guillemets(self.chemin_mac)} %F
Icon={icone}
StartupWMClass={ligne(self.cle)}
Categories={genre};
Terminal=false
StartupNotify=false
{'' if menu else 'NoDisplay=true' + chr(10)}{'MimeType=' + ';'.join(mimes) + ';' + chr(10) if mimes else ''}Actions=arret;

[Desktop Action arret]
Name=Stop macOS
Name[fr]=Arrêter macOS
Exec={lance} --arret
''')

    def montrer(self):
        self.regler(menu=True)

    def oublier(self):
        for f in [self.entree, *ICONES.glob(f'*/apps/{self.cle}.png')]:
            f.unlink(missing_ok=True)


def ligne(t):
    return ''.join(c for c in str(t) if c.isprintable()).replace('\\', '')


def guillemets(t):
    """Argument d'une ligne Exec= (règles freedesktop)."""
    t = ligne(t).replace('%', '%%')
    for c in '"`$':
        t = t.replace(c, '\\\\' + c)
    return f'"{t}"'


def image_icns(chemin):
    """Plus grande image d'un .icns (blocs PNG ou JPEG 2000 ; à défaut, lecteur de Pillow)."""
    d, p, mieux = chemin.read_bytes(), 8, None
    while p + 8 <= len(d):
        n = struct.unpack('>I', d[p + 4:p + 8])[0]
        if n < 8:
            break
        b = d[p + 8:p + n]
        if b[:8] == b'\x89PNG\r\n\x1a\n' or b[4:8] == b'jP  ':
            i = Image.open(io.BytesIO(b))
            if not mieux or i.width > mieux.width:
                mieux = i
        p += n
    return (mieux or Image.open(chemin)).convert('RGBA')


def nom_affiche(app, info, langue):
    for f, lire in ((app / 'Contents/Resources/InfoPlist.loctable', lambda t: t.get(langue, {})),
                    (app / f'Contents/Resources/{langue}.lproj/InfoPlist.strings', lambda t: t)):
        try:
            t = lire(plistlib.loads(f.read_bytes()))
        except Exception:  # absent, ou .strings au format texte
            continue
        if t.get('CFBundleDisplayName') or t.get('CFBundleName'):
            return t.get('CFBundleDisplayName') or t['CFBundleName']
    return info.get('CFBundleDisplayName') or info.get('CFBundleName') or app.stem


def ouvrir(chemin):
    """App décrite par son Info.plist ; lève une exception si ce n'est pas une application macOS."""
    info = plistlib.loads((chemin / 'Contents/Info.plist').read_bytes())
    return App(chemin, str(info['CFBundleIdentifier']), str(nom_affiche(chemin, info, 'fr' if FR else 'en')), info)


def lister():
    apps = {}
    for d in DOSSIERS:
        for a in sorted(d.glob('*.app')):
            try:
                app = ouvrir(a)
            except Exception:
                continue
            apps.setdefault(app.ident, app)
    return sorted(apps.values(), key=lambda a: a.nom.casefold())


def actualiser_menu():
    subprocess.run(['update-desktop-database', '-q', str(ENTREES)], check=False)
    types_fichiers.proteger_defauts(ENTREES)
    if (ICONES / 'index.theme').exists():
        subprocess.run(['gtk-update-icon-cache', '-q', '-f', str(ICONES)], check=False)


def completer():
    """Entrée cachée pour chaque application qui n'en a pas, et retrait de celles d'applications disparues. À faire avant
    l'ouverture des fenêtres : GNOME ne cherche l'icône d'une fenêtre qu'à son apparition. Renvoie vrai si quelque chose a changé."""
    apps = lister()
    if not apps: # fichiers d'Apple absents : ne rien conclure
        return False
    neuves = [a for a in apps if not a._entree_a(f'StartupWMClass={ligne(a.cle)}')] # absente, ou d'une version précédente
    for a in neuves:
        a.regler()
    connues, perdues = {a.cle for a in apps}, 0
    for f in ENTREES.glob('openmac-*.desktop'):
        if f.stem not in connues:
            a = App(f, f.stem.removeprefix('openmac-'), '', {})
            if not a.dans_menu and not a.ouvre_avec: # jamais un choix de l'utilisateur
                a.oublier()
                perdues += 1
    return bool(neuves or perdues)


def installer_launcher():
    """Met le Launcher lui-même dans le menu de Linux."""
    ENTREES.mkdir(parents=True, exist_ok=True)
    (ICONES / f'scalable/apps/{LAUNCHER}.svg').unlink(missing_ok=True) # ancienne icône
    logo = Image.open(PROTO.parent / 'images/logo.png')
    for t in (*TAILLES, 512):
        o = ICONES / f'{t}x{t}/apps/{LAUNCHER}.png'
        o.parent.mkdir(parents=True, exist_ok=True)
        logo.resize((t, t), Image.LANCZOS).save(o)
    (ENTREES / f'{LAUNCHER}.desktop').write_text(f'''[Desktop Entry]
Type=Application
Name=macOS Launcher
Name[fr]=Launcher macOS
GenericName=macOS Apps
GenericName[fr]=Applications macOS
Comment=Start macOS, open and install its apps
Comment[fr]=Démarrer macOS, lancer et installer ses applications
Keywords=macOS;Apple;Mac;Tatin;OpenMac;
Exec={guillemets(PROTO / 'launcher/launcher.py')} %f
Icon={LAUNCHER}
StartupWMClass={LAUNCHER}
Categories=Utility;
MimeType=application/x-apple-diskimage;
Terminal=false
''')


def retirer_tout():
    n = 0
    for f in [*ENTREES.glob('openmac-*.desktop'), *ICONES.glob('*/apps/openmac-*.png')]:
        n += f.suffix == '.desktop' and 'NoDisplay=true' not in f.read_text(errors='replace')
        f.unlink()
    return n
