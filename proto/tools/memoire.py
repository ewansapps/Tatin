#!/usr/bin/env python3
"""Mémoire réelle (PSS : pages partagées divisées entre leurs utilisateurs) des processus openmac.
Usage : memoire.py [n]   (n : nombre de processus détaillés)"""
import collections, glob, os, re, sys
def categorie(nom, perm):
    if 'dyld_shared_cache' in nom: return 'cache dyld ' + ('modifié' if 'w' in perm else 'lecture')
    if nom.startswith('/memfd:'): return 'memfd ' + nom[7:].split(' ')[0]
    if 'openmac.mem' in nom: return 'shm openmac.mem'
    if nom.startswith('/dev/shm/'): return 'shm ' + re.sub(r'[0-9]+', 'N', nom[9:].split(' ')[0])
    if nom.startswith('/dev/nvidia'): return 'nvidia'
    if not nom: return 'anonyme'
    if nom.startswith('['): return nom
    return 'fichiers'
def lire(pid):
    t = collections.defaultdict(lambda: [0, 0, 0, 0]); cat = None; grosses = []
    # un démon passé par dispatch_main() n'a plus de thread principal : lire par un thread vivant
    for tid in os.listdir(f'/proc/{pid}/task'):
        try: lignes = open(f'/proc/{pid}/task/{tid}/smaps', errors='replace').readlines()
        except OSError: continue
        if lignes: break
    else: raise OSError
    for l in lignes:
        m = re.match(r'([0-9a-f]+)-([0-9a-f]+) (\S+) \S+ \S+ \d+ *(.*)', l)
        if m:
            cat = categorie(m[4].strip(), m[3]); grosses.append([0, m[1], (int(m[2], 16) - int(m[1], 16)) >> 10, m[3], m[4].strip()[-50:]])
            continue
        k, _, v = l.partition(':')
        i = {'Pss': 0, 'Rss': 1, 'Private_Dirty': 2, 'Swap': 3}.get(k)
        if i is not None:
            v = int(v.split()[0]); t[cat][i] += v
            if i == 0: grosses[-1][0] = v
    return t, sorted(grosses, reverse=True)
n = int(sys.argv[1]) if len(sys.argv) > 1 else 4
procs = []; total = collections.defaultdict(lambda: [0, 0, 0, 0])
def pids():
    for d in glob.glob('/proc/[0-9]*'):
        try: fils = os.listdir(d + '/task')
        except OSError: continue
        for t in fils:
            try:
                if os.path.basename(os.readlink(f'{d}/task/{t}/exe')).split(' ')[0] == 'openmac': yield d[6:]; break
            except OSError: pass
for p in pids():
    try: t, g = lire(p); cmd = open(f'/proc/{p}/cmdline').read().split('\0')
    except OSError: continue
    nom = next((os.path.basename(a) for a in cmd[1:] if re.match(r'/(System|usr|Applications|Library|bin|sbin|opt|Users)\b.*/[^/]+$', a) and not a.endswith('rootfs')), '?')
    procs.append((sum(v[0] for v in t.values()), sum(v[1] for v in t.values()), p, nom, t, g))
    for c, v in t.items():
        for i in range(4): total[c][i] += v[i]
procs.sort(key=lambda x: -x[0])
Mo = lambda k: f'{k / 1024:8.0f}'
print(f'{len(procs)} processus ; PSS {Mo(sum(p[0] for p in procs))} Mo, somme des RSS {Mo(sum(p[1] for p in procs))} Mo')
for p in procs: print(Mo(p[0]), 'Mo', f'(RSS{Mo(p[1])})', p[2], p[3])
print('\npar catégorie (PSS, privé modifié, swap) :')
for c, v in sorted(total.items(), key=lambda x: -x[1][0])[:16]: print(Mo(v[0]), Mo(v[2]), Mo(v[3]), c)
for p in procs[:n]:
    print(f'\n{p[3]} :')
    for c, v in sorted(p[4].items(), key=lambda x: -x[1][0])[:6]: print(Mo(v[0]), Mo(v[2]), c)
    for g in p[5][:10]: print('   ', Mo(g[0]), 'sur', Mo(g[2]), g[1], g[3], g[4])
shm = sum(os.stat(f).st_blocks * 512 for f in glob.glob('/dev/shm/openmac*'))
print(f'\n/dev/shm/openmac* : {shm >> 20} Mo dans {len(glob.glob("/dev/shm/openmac*"))} fichiers')
