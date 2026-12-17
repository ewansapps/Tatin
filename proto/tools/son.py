#!/usr/bin/env python3
"""Pont audio entre le pilote macOS OpenMacAudio (son/) et PipeWire.

Le pilote écrit le mélange de coreaudiod (stéréo, flottants 32 bits, 48 kHz)
dans le tube /tmp/openmac-son, au rythme de l'horloge du système, par paquets.
pw-cat le joue au rythme de la carte son. Lu directement, ce tube se vidait
par moments : pw-cat manquait de son ou bloquait (crépitement régulier).

Ici, une réserve tampon garde environ CIBLE images d'avance devant pw-cat :
- s'il manque du son, on donne du silence (pw-cat ne bloque jamais) ;
- la dérive entre les deux horloges est corrigée en retirant ou en doublant
  une seule image de temps en temps (inaudible).
Usage : son.py [volume 0..1]   (SON_TRACE=1 : statistiques chaque seconde)
"""
import fcntl, os, select, struct, subprocess, sys, time

TUBE = '/tmp/openmac-son'
IMAGE = 8                      # 2 voies × 4 octets
TAUX = 48000
CIBLE = 1536                   # réserve visée (32 ms)
PAQUET = 256                   # images données à pw-cat à la fois
FIONREAD = 0x541B
F_SETPIPE_SZ = 1031

volume = sys.argv[1] if len(sys.argv) > 1 else '1'
pw = subprocess.Popen(['pw-cat', '--playback', '--raw', '--format', 'f32', '--rate', str(TAUX), '--channels', '2',
                       '--latency', '20ms', '--media-category', 'Playback', '--volume', volume,
                       *(['--target', os.environ['SON_CIBLE']] if os.environ.get('SON_CIBLE') else []), '-'],
                      stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
sortie = pw.stdin.fileno()
fcntl.fcntl(sortie, F_SETPIPE_SZ, 65536)
os.set_blocking(sortie, False)

if not os.path.exists(TUBE):
    os.mkfifo(TUBE, 0o600)
entree = os.open(TUBE, os.O_RDWR | os.O_NONBLOCK)  # jamais de fin de fichier, même sans pilote
fcntl.fcntl(entree, F_SETPIPE_SZ, 65536)

def en_attente(fd):
    n = bytearray(4)
    fcntl.ioctl(fd, FIONREAD, n)
    return struct.unpack('i', n)[0] // IMAGE

copie = open(os.environ['SON_COPIE'], 'wb') if os.environ.get('SON_COPIE') else None  # ce qui part vers pw-cat
reserve = bytearray()
SILENCE = bytes(IMAGE * PAQUET)
stats = {'silence': 0, 'retirées': 0, 'doublées': 0, 'jetées': 0}
trace = os.environ.get('SON_TRACE')
derniere = time.monotonic()
moyenne = float(CIBLE)

while pw.poll() is None:
    select.select([entree], [], [], 0.004)
    try:
        while True:
            d = os.read(entree, 65536)
            if not d: break
            reserve += d
    except BlockingIOError:
        pass
    total = len(reserve) // IMAGE + en_attente(sortie)
    moyenne += (total - moyenne) * 0.01
    if total > 4 * CIBLE:                       # retard accumulé (ex. après un arrêt) : rattraper d'un coup
        jeter = (total - CIBLE) - en_attente(sortie)
        if jeter > 0:
            del reserve[:jeter * IMAGE]
            stats['jetées'] += jeter
    elif moyenne > 1.5 * CIBLE and len(reserve) >= 2 * IMAGE:   # horloge du pilote plus rapide
        del reserve[:IMAGE]
        stats['retirées'] += 1
        moyenne -= 1
    elif moyenne < 0.5 * CIBLE and len(reserve) >= IMAGE:       # plus lente
        reserve[0:0] = reserve[:IMAGE]
        stats['doublées'] += 1
        moyenne += 1
    # remplir la sortie jusqu'à la cible ; du silence si la réserve est vide
    while en_attente(sortie) < CIBLE:
        if len(reserve) >= IMAGE * PAQUET:
            bloc = bytes(reserve[:IMAGE * PAQUET])
        elif len(reserve) >= IMAGE:
            n = len(reserve) // IMAGE * IMAGE
            bloc = bytes(reserve[:n])
        else:
            bloc = SILENCE
        try:
            ecrit = os.write(sortie, bloc)
        except BlockingIOError:
            break
        except BrokenPipeError:
            sys.exit(0)
        ecrit -= ecrit % IMAGE
        if copie: copie.write(bloc[:ecrit])
        if bloc is not SILENCE:
            del reserve[:ecrit]
        else:
            stats['silence'] += ecrit // IMAGE
    if trace and time.monotonic() - derniere >= 1:
        derniere = time.monotonic()
        print(f'réserve {len(reserve) // IMAGE} + tube {en_attente(sortie)} images ; {stats}', file=sys.stderr, flush=True)
