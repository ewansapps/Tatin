"""État de la session macOS et commandes : démarrer, arrêter, ouvrir une application."""
import os, signal, struct, subprocess, time
from pathlib import Path
from catalogue import PROTO
from langue import T

D = Path(os.environ.get('XDG_RUNTIME_DIR') or '/tmp')
PID, FENETRES = D / 'openmac-fenetres.pid', D / 'openmac-fenetres'
ETEINT, DEMARRAGE, MARCHE, ARRET, BUREAU, AUTRE = 'eteint', 'demarrage', 'marche', 'arret', 'bureau', 'autre'


def _pid(f):
    try:
        p = int(f.read_text())
        os.kill(p, 0)
        return p
    except (OSError, ValueError):
        return 0


def _processus():
    """(pid du bureau macOS complet, présence d'autres processus macOS)."""
    bureaux, parents, autres = [], {}, False
    for d in Path('/proc').iterdir():
        if not d.name.isdigit():
            continue
        try:
            c = (d / 'cmdline').read_bytes().split(b'\0')
        except OSError:
            continue
        if c[0] == b'./openmac':
            autres = True
        elif len(c) > 1 and c[1].endswith(b'tools/bureau.sh'):
            try:
                parents[int(d.name)] = int((d / 'stat').read_text().rpartition(')')[2].split()[1])
            except OSError:
                continue
            bureaux.append(int(d.name))
    return next((p for p in bureaux if parents[p] not in bureaux), 0), autres


def etat():
    if _pid(PID):
        return MARCHE if Path(f'{PID}.pret').exists() or time.time() - PID.stat().st_mtime > 180 else DEMARRAGE
    if _pid(Path(f'{PID}.fin')):
        return ARRET
    bureau, autres = _processus()
    return BUREAU if bureau else AUTRE if autres else ETEINT


def arret_auto():
    """Secondes avant l'arrêt automatique une fois les applications fermées (0 : jamais)."""
    try:
        return int(Path(f'{PID}.pret').read_text())
    except (OSError, ValueError):
        return 0


def ouvertes():
    """{identifiant: nom} des applications ouvertes en mode fenêtres (fenetres/partage.h)."""
    r = {}
    for f in FENETRES.glob('*.app'):
        try:
            with open(f, 'rb') as h:
                d = h.read(240)
            if len(d) == 240 and struct.unpack('<I', d[:4])[0] == 0x4e45464f and Path(f'/proc/{f.stem}/task').exists():
                r[d[112:240].split(b'\0')[0].decode(errors='replace')] = d[48:112].split(b'\0')[0].decode(errors='replace')
        except OSError:
            pass
    return r


def _executer(cmd, **env):
    """Lance un outil et attend sa fin ; renvoie un message d'erreur ou None."""
    r = subprocess.run(cmd, cwd=PROTO, env={**os.environ, 'SANS_NOTIF': '1', **env}, stdin=subprocess.DEVNULL,
                       stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True, errors='replace', start_new_session=True)
    return None if not r.returncode else (r.stderr.strip().splitlines() or [T('erreur inconnue', 'unknown error')])[-1]


def ouvrir(app, fichiers=()):
    return _executer(['tools/app.sh', '--fichiers', app.chemin_mac, *map(str, fichiers)])


def demarrer():
    return _executer(['tools/app.sh', '--demarrer'])


def carte_graphique():
    """Carte NVIDIA et pilote Metal NullMoth présents (comme dans tools/app.sh)."""
    return Path('/dev/nvidiactl').exists() and (PROTO.parent / 'apple-binaries/rootfs/Library/GPUBundles/NVMTLDriver.bundle').is_dir()


def demarrer_bureau():
    env = {k: v for k, v in os.environ.items() if k not in ('SANS_FENETRE', 'FENETRES')}
    with open(D / 'openmac-bureau.log', 'w') as j:
        r = subprocess.run(['tools/bureau.sh', '-t', '864000'], cwd=PROTO, env={**env, 'GPU': os.environ.get('GPU', '2' if carte_graphique() else '0')}, stdin=subprocess.DEVNULL,
                           stdout=j, stderr=j, start_new_session=True)
    return None if r.returncode in (0, 130, 143, -signal.SIGTERM) else T(f'Le bureau macOS s’est arrêté (voir {j.name}).', f'The macOS desktop has stopped (see {j.name}).')


def arreter():
    if _pid(PID):
        return _executer(['tools/app.sh', '--arret'])
    bureau, _ = _processus()
    if bureau:
        os.kill(bureau, signal.SIGTERM)
