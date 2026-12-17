#!/usr/bin/env python3
"""Rapport à joindre à un signalement : tools/rapport.py [fichier]   (ou ./installer.sh --rapport, --report)

N'envoie rien : écrit un fichier texte, à relire avant de le publier. Il est toujours en anglais, sauf les messages d'openmac.
Les journaux ne sont jamais recopiés en entier (ils peuvent contenir des noms de fichiers, des sites ou du texte) : seules
leurs lignes de plantage le sont, car elles ne contiennent que des adresses. Le reste passe par anonymiser()."""
import os, platform, pwd, re, shutil, socket, subprocess, sys, time
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent.parent / 'launcher'))
from langue import T

PROTO = Path(__file__).resolve().parent.parent
RACINE = PROTO.parent
BIN = RACINE / 'apple-binaries'
SESSION = Path('/tmp/openmac-session')
EXECUTION = Path(os.environ.get('XDG_RUNTIME_DIR') or '/tmp')
H = r'(?:0x[0-9a-f]+|\(nil\)|0)'
PLANTAGE = re.compile(rf"\[openmac(?: \d+)?\] (?:\*\*\* [\w ()]+ à l'adresse {H} \(rip={H} rsp={H}\)|abort : pile Apple(?: {H})+)")
SUITE = re.compile(rf"\s+(?:(?:r\w\w={H} ?)+|pile d'appels \(via rbp\) :|{H})\s*")


def commande(*c, **env):
    try:
        r = subprocess.run([str(x) for x in c], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace',
                           timeout=60, cwd=RACINE, env={**os.environ, 'LC_ALL': 'C.UTF-8', **env})
        return r.stdout.strip()
    except (OSError, subprocess.TimeoutExpired):
        return ''


def lire(f):
    try:
        return Path(f).read_text(errors='replace')
    except OSError:
        return ''


def anonymiser(t):
    """Retire dossiers personnels, nom d'utilisateur, vrai nom, nom de la machine, adresses e-mail, réseau et identifiants."""
    moi = pwd.getpwuid(os.getuid())
    for d in sorted({str(RACINE), os.path.realpath(RACINE)}, key=len, reverse=True):
        t = t.replace(d, '<project>')
    for d in sorted({moi.pw_dir, str(Path.home()), os.path.realpath(moi.pw_dir)}, key=len, reverse=True):
        t = t.replace(d, '~')
    t = re.sub(r'/(?:home|media|mnt|run/media)/[^\s\'":,;)]+', '<path>', t)
    t = re.sub(r'(?:/Users/mac|~)/[^\n\'":;)]+', '<personal file>', t)
    t = re.sub(r'\b[a-z][a-z0-9+.-]*://[^\s\'")]+', lambda m: m[0] if 'github.com/' in m[0] else '<url>', t, flags=re.I)
    t = re.sub(r'[\w.+-]+@[\w-]+(?:\.[\w-]+)+', '<email>', t)
    t = re.sub(r'\b(?:[0-9a-f]{2}:){5}[0-9a-f]{2}\b', '<mac address>', t, flags=re.I)
    t = re.sub(r'\b[0-9a-f]{8}-(?:[0-9a-f]{4}-){3}[0-9a-f]{12}\b', '<uuid>', t, flags=re.I)
    vrai = moi.pw_gecos.split(',')[0].strip()
    for mot, par in [(vrai, '<name>'), *((m, '<name>') for m in vrai.split() if len(m) > 2), (moi.pw_name, '<user>'), (socket.gethostname(), '<host>')]:
        if len(mot) > 1:
            t = re.sub(rf'(?<!\w){re.escape(mot)}(?!\w)', par, t, flags=re.I)
    return t


def cartes():
    noms = [re.sub(r'^\S+ ', '', l) for l in commande('lspci').splitlines() if re.search(r'VGA|3D controller|Display controller', l)]
    v = lire('/sys/module/nvidia/version').strip()
    return '; '.join(noms) + (f' (NVIDIA driver {v})' if v else '') or 'unknown'


def machine():
    os_ = dict(l.split('=', 1) for l in lire('/etc/os-release').splitlines() if '=' in l)
    cpu = re.search(r'model name\s*: (.*)', lire('/proc/cpuinfo'))
    mem = re.search(r'MemTotal:\s*(\d+)', lire('/proc/meminfo'))
    e = os.environ.get
    bureau = e('XDG_CURRENT_DESKTOP') or 'unknown'
    modif = commande('git', 'status', '--porcelain', '--untracked-files=no')
    v = re.search(r'ProductVersion</key>\s*<string>([^<]+).*?ProductBuild|ProductVersion</key>\s*<string>([^<]+)', lire(BIN / 'system/System/Library/CoreServices/SystemVersion.plist'), re.S)
    b = re.search(r'ProductBuildVersion</key>\s*<string>([^<]+)', lire(BIN / 'system/System/Library/CoreServices/SystemVersion.plist'))
    return [('Tatin version', (commande('git', 'log', '-1', '--format=%h (%cs)') or 'unknown') + (', modified locally' if modif else '')),
            ('Distribution', os_.get('PRETTY_NAME', 'unknown').strip('"')), ('Kernel', platform.release()),
            ('Processor', cpu[1] if cpu else 'unknown'), ('Memory', f'{int(mem[1]) / 1048576:.0f} GB' if mem else 'unknown'), ('Graphics', cartes()),
            ('Desktop', f'{bureau}, {e("XDG_SESSION_TYPE") or "unknown session type"}'), ('Screen area', commande(PROTO / 'tools/fenetres', '--ecran') or 'unknown'),
            ('Language', e('LC_ALL') or e('LC_MESSAGES') or e('LANG') or 'not set'),
            ('macOS', f'{v[1] or v[2]} ({b[1]})' if v and b else 'not installed'),
            ('Metal driver', 'installed' if (BIN / 'rootfs/Library/GPUBundles/NVMTLDriver.bundle').is_dir() else 'not installed'),
            ('Free disk space', f'{shutil.disk_usage(RACINE).free / 1e9:.0f} GB')]


def plantages(maxi=12):
    """Lignes de plantage des journaux : dernière session, puis sessions précédentes. Les répétitions sont comptées."""
    vus = {}
    dossiers = [SESSION, *sorted((BIN / 'donnees/plantages').glob('*/'), reverse=True)[:5]]
    for d in dossiers:
        for f in sorted(d.glob('*.log')):
            lignes, i = lire(f).splitlines(), 0
            while i < len(lignes):
                m = PLANTAGE.fullmatch(lignes[i].strip())
                i += 1
                if not m:
                    continue
                bloc = [re.sub(r'\[openmac \d+\]', '[openmac]', m[0])]
                while i < len(lignes) and len(bloc) < 24 and SUITE.fullmatch(lignes[i]):
                    bloc.append(lignes[i])
                    i += 1
                nom = re.sub(r'-[0-9a-f]{8}(?=\.log$)', '', f.name)
                cle = nom, tuple(l for l in bloc[1:] if re.fullmatch(rf'\s+{H}\s*', l)) or bloc[0]
                quand = 'last session' if d == SESSION else 'previous session'
                vus.setdefault(cle, [quand, bloc, 0])[2] += 1
    return [f'--- {nom} ({q}, {n} time{"s" if n > 1 else ""})\n' + '\n'.join(b) for (nom, _), (q, b, n) in list(vus.items())[:maxi]]


def main():
    cible = Path(sys.argv[1] if len(sys.argv) > 1 else RACINE / 'tatin-report.txt').absolute()
    parties = []
    parties.append(('./installer.sh --check', commande(RACINE / 'installer.sh', '--check', OPENMAC_LANGUE='en')))
    essais = lire(BIN / 'tests.log').splitlines()
    echecs = [l for l in essais if l.startswith('ECHEC')]
    parties.append(('Tests', '\n'.join(echecs[:20] + [l for l in essais if l.startswith('---')][-1:]) or 'never run'))
    parties.append(('Last session', '\n'.join(lire(EXECUTION / 'openmac-fenetres.log').splitlines()[-15:]) or 'none'))
    parties.append(('Crashes', '\n'.join(plantages()) or 'none found'))
    # « System » : valeurs choisies une à une, sans rien de personnel ; l'anonymiser masquerait une distribution qui a donné son nom à la machine
    texte = f'Tatin report, {time.strftime("%Y-%m-%d")}\n\n=== System\n' + '\n'.join(f'{k}: {v}' for k, v in machine()) + '\n\n' + \
            anonymiser('\n\n'.join(f'=== {t}\n{c}' for t, c in parties)) + '\n'
    cible.write_text(texte)
    print(T(f'Rapport écrit : {cible}\nRien n’a été envoyé. Relis-le, puis joins-le à ton signalement :\n  https://github.com/ewansapps/Tatin/issues/new/choose',
            f'Report written: {cible}\nNothing has been sent. Read it, then attach it to your issue:\n  https://github.com/ewansapps/Tatin/issues/new/choose'))


if __name__ == '__main__':
    main()
