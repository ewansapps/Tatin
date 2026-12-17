#!/usr/bin/env python3
"""Sons et instruments de GarageBand : télécharge les paquets qui manquent sur le
serveur d'Apple (la liste vient de l'application) et les range dans rootfs/Library.

Usage : tools/sons-garageband.py                 liste des groupes et de leur taille
        tools/sons-garageband.py instruments     installe un ou plusieurs groupes
Groupes : essentiels, instruments, batteries, ios, tout — ou le nom exact d'un paquet.
Interruption possible (Ctrl+C) : relancer la même commande reprend là où c'était.
"""
import glob, os, plistlib, re, shutil, subprocess, sys
ICI = os.path.dirname(os.path.realpath(__file__))
APPLE = os.path.realpath(ICI + '/../../apple-binaries')
ROOT = APPLE + '/rootfs'
TEMP = APPLE + '/donnees/telechargements'
BASE = 'https://audiocontentdownload.apple.com/'
DOSSIER = 'lp10_ms3_content_2016/'
GROUPES = {
    'essentiels': ('Sons de base manquants', ['GBCoreContent10', 'GBCoreContent10-2']),
    'instruments': ('Instruments et boucles supplémentaires', ['GBPremiumContent10']),
    'batteries': ('Batteurs et batteries (4 styles)', ['GBStereoDrumKitsSongwriter', 'GBStereoDrumKitsAlternative',
                                                       'GBStereoDrumKitsRock', 'GBStereoDrumKitsRnB']),
    'ios': ('Compatibilité avec les projets iPhone / iPad', ['GarageBandforiPadCompatibilityContent']),
}
# seuls endroits où un paquet de sons a le droit d'écrire
PERMIS = re.compile(r'(\./)?Library(/(Application Support(/(GarageBand|Logic)(/.*)?)?|Audio(/.*)?)?)?/?')

def charger():
    f = glob.glob(ROOT + '/Applications/GarageBand.app/Contents/Resources/garageband*.plist')
    if not f: sys.exit("GarageBand n'est pas installé dans rootfs/Applications")
    d = plistlib.load(open(sorted(f)[-1], 'rb'))
    return d['Packages'], {g['Name']: g['Packages'] for g in d['Content']}

def present(p):
    f = p['FileCheck']
    return all(os.path.exists(ROOT + x) for x in ([f] if isinstance(f, str) else f))

def taille(p, cle):
    v = p.get(cle, 0)
    return v if isinstance(v, (int, float)) else 0

def installer(p):
    url = BASE + os.path.normpath(DOSSIER + p['DownloadName'])
    if '..' in url or not url.endswith('.pkg'): raise RuntimeError('adresse inattendue : ' + url)
    pkg = f"{TEMP}/{os.path.basename(url)}"
    if not os.path.exists(pkg):
        subprocess.run(['curl', '-fL', '--proto', '=https', '--proto-redir', '=https', '--retry', '3', '-C', '-', '-#', '-o', pkg + '.partiel', url], check=True)
        os.rename(pkg + '.partiel', pkg)
    d = pkg + '.ouvert'
    shutil.rmtree(d, ignore_errors=True); os.mkdir(d)
    try:
        subprocess.run(['bsdtar', '-xf', pkg, '-C', d], check=True)
        charges = glob.glob(d + '/**/Payload', recursive=True)
        if not charges: raise RuntimeError('paquet sans contenu')
        for c in charges:
            noms = subprocess.run(['bsdtar', '-tf', c], check=True, capture_output=True, text=True).stdout.splitlines()
            info = open(os.path.dirname(c) + '/PackageInfo', errors='replace').read()
            m = re.search(r'install-location="([^"]*)"', info)
            lieu = (m[1] if m else '/').strip('/')
            for n in noms:
                v = os.path.normpath(os.path.join(lieu, n))
                if v != '.' and ('..' in n.split('/') or not PERMIS.fullmatch(v)): raise RuntimeError('emplacement refusé : ' + v)
            # vérifié dans un dossier à part, puis copié
            x = d + '/fichiers/' + lieu; os.makedirs(x, exist_ok=True)
            subprocess.run(['bsdtar', '-xf', c, '-C', x, '--no-same-owner'], check=True)
        for r, ds, fs in os.walk(d + '/fichiers'):
            for n in ds + fs:
                if os.path.islink(f'{r}/{n}'): raise RuntimeError('lien symbolique refusé : ' + n)
        subprocess.run(['chmod', '-R', 'u+rwX,go+rX', d + '/fichiers'], check=True)
        subprocess.run(['cp', '-a', '--reflink=auto', d + '/fichiers/Library', ROOT + '/'], check=True)
    finally:
        shutil.rmtree(d, ignore_errors=True)
    if not present(p): raise RuntimeError("le fichier témoin n'est pas là après l'installation")
    os.unlink(pkg)

def main():
    P, C = charger()
    manque = lambda noms: [n for n in dict.fromkeys(noms) if n in P and not present(P[n])]
    tous = {g: manque([n for c in cs for n in C.get(c, [])]) for g, (_, cs) in GROUPES.items()}
    tous['tout'] = list(dict.fromkeys(n for l in tous.values() for n in l))
    go = lambda noms, cle: sum(taille(P[n], cle) for n in noms) / 1e9
    if len(sys.argv) < 2:
        for g, l in tous.items():
            t = GROUPES[g][0] if g in GROUPES else 'Tous les groupes ci-dessus'
            print(f'{g:12} {t} : ' + (f'{len(l)} paquets, {go(l, "DownloadSize"):.1f} Go à télécharger, {go(l, "InstalledSize"):.1f} Go installés' if l else 'déjà complet'))
        print(f'\nPlace libre : {shutil.disk_usage(ROOT).free / 1e9:.0f} Go\nInstaller : tools/sons-garageband.py NOM_DU_GROUPE')
        return
    choix = []
    for a in sys.argv[1:]:
        if a in tous: choix += tous[a]
        elif a in P: choix += manque([a])
        else: sys.exit(f'groupe inconnu : {a} (lancer sans rien pour la liste)')
    choix = list(dict.fromkeys(choix))
    if not choix: print('déjà installé'); return
    if 'openmac' in subprocess.run(['ss', '-xl'], capture_output=True, text=True).stdout: sys.exit('ferme d\'abord le bureau macOS, puis relance cette commande')
    besoin = go(choix, 'InstalledSize') + 3 * max(taille(P[n], 'InstalledSize') for n in choix) / 1e9 + 2
    if shutil.disk_usage(ROOT).free / 1e9 < besoin: sys.exit(f'place insuffisante : il faut environ {besoin:.0f} Go libres')
    os.makedirs(TEMP, exist_ok=True)
    rates = []
    for i, n in enumerate(choix, 1):
        print(f'[{i}/{len(choix)}] {n} ({taille(P[n], "DownloadSize") / 1e6:.0f} Mo)', flush=True)
        try: installer(P[n])
        except (subprocess.CalledProcessError, RuntimeError, OSError) as e: print('  échec :', e, file=sys.stderr); rates.append(n)
    print(f'{len(choix) - len(rates)} paquet(s) installé(s)' + (f', {len(rates)} en échec : relance la commande pour réessayer' if rates else ''))
    sys.exit(bool(rates))

try: main()
except KeyboardInterrupt: sys.exit('\ninterrompu : relance la même commande pour reprendre')
