"""Entrées simulées et captures pour les scénarios de tools/essai.sh."""
import os, struct, subprocess, time
T = '/tmp/openmac-entrees'
if not os.path.exists(T): os.mkfifo(T, 0o600)
f = os.open(T, os.O_RDWR | os.O_NONBLOCK)
ICI = os.path.dirname(os.path.abspath(__file__))
SORTIE = os.environ.get('SORTIE', '/tmp')
def ev(t, x=0, y=0, c=0, d=.04): os.write(f, struct.pack('<IiiI', t, x, y, c)); time.sleep(d)
def clic(x, y, d=.6): ev(1, x, y); ev(2, x, y); ev(3, x, y); time.sleep(d)
def touche(*codes, avec=()):
    for m in avec: ev(4, c=m)
    for c in codes: ev(4, c=c); ev(5, c=c)
    for m in avec: ev(5, c=m)
def cap(nom): subprocess.run(['python3', ICI + '/capture.py', '/tmp/openmac-ecran', f'{SORTIE}/{nom}.png'])
def piles(motif, nom, n=30):
    """piles macOS du premier processus openmac dont la commande contient motif"""
    for p in subprocess.run(['pgrep', '-f', r'^\./openmac .*' + motif], capture_output=True, text=True).stdout.split()[:1]:
        open(f'{SORTIE}/{nom}.txt', 'w').write(subprocess.run([ICI + '/piles.sh', p, str(n)], capture_output=True, text=True).stdout)
def glisse(x, y, x2, y2, pas=12):
    ev(1, x, y); ev(2, x, y, d=.2)
    for i in range(1, pas + 1): ev(1, x + (x2 - x) * i // pas, y + (y2 - y) * i // pas)
    time.sleep(.2); ev(3, x2, y2)
