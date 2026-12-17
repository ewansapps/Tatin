"""Revue d'applications : dans une session déjà lancée, ouvre chaque application par « open »,
attend, capture l'écran, note si elle tourne encore et ses erreurs graves, puis l'arrête.
Usage : revue.py secondes_par_application App [App...]   (captures et bilan dans $SORTIE)"""
import os, re, signal, subprocess, sys, time
from evenements import ICI, SORTIE, cap
J = '/tmp/openmac-session'
ATTENTE = int(sys.argv[1])
def pids(app):
    r = subprocess.run(['pgrep', '-f', r'^\./openmac .*/' + re.escape(app) + r'\.app/Contents/MacOS/'], capture_output=True, text=True)
    return [int(p) for p in r.stdout.split()]
bilan = open(f'{SORTIE}/bilan.txt', 'a')
for app in sys.argv[2:]:
    nom = app.replace(' ', '_')
    avant = {f: os.path.getsize(f'{J}/{f}') for f in os.listdir(J)}
    try: subprocess.run([ICI + '/lancer.sh', app], env={**os.environ, 'OUVRIR': '1'}, stdout=open(f'{J}/open-{nom}.log', 'wb'), stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL, timeout=60)
    except subprocess.TimeoutExpired: print(f'-- {app} : « open » ne répond pas en 60 s', file=bilan)
    time.sleep(ATTENTE)
    cap(nom)
    p = pids(app)
    graves = {}
    for f in sorted(os.listdir(J)):
        try:
            with open(f'{J}/{f}', 'rb') as h:
                h.seek(avant.get(f, 0)); t = h.read().decode('utf8', 'replace')
        except OSError: continue
        m = re.findall(r'.*(?:openmac[^\]]*\] \*\*\*|abort : pile|Terminating app|Fatal error|message de plantage|dyld\[\d+\]).*', t)
        if m: graves[f] = [x[:230] for x in m[:3]]
    print(f'== {app} : {"en marche" if p else "ARRÊTÉE"}', file=bilan)
    for f, m in graves.items():
        for x in m: print(f'   {f} : {x}', file=bilan)
    bilan.flush()
    for q in p:
        try: os.kill(q, signal.SIGTERM)
        except OSError: pass
    time.sleep(3)
    for q in pids(app):
        try: os.kill(q, signal.SIGKILL)
        except OSError: pass
    time.sleep(1)
