#!/usr/bin/env python3
"""Menu d'applications de Linux. Le choix des applications se fait dans le Launcher (launcher/launcher.py).

Usage : tools/menu.py              met le Launcher dans le menu et actualise les applications déjà choisies
        tools/menu.py --fiches     prépare seulement les entrées cachées (icônes des fenêtres dans les docks)
        tools/menu.py --retirer    enlève les applications macOS du menu (le Launcher reste) ; ou --remove
"""
import sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent.parent / 'launcher'))
import catalogue
from langue import T

if sys.argv[1:] in (['--retirer'], ['--remove']):
    print(catalogue.retirer_tout(), T('applications retirées du menu', 'apps removed from the menu'))
elif sys.argv[1:] == ['--fiches']:
    if not catalogue.completer():
        sys.exit()
elif sys.argv[1:]:
    sys.exit(__doc__)
else:
    catalogue.completer()
    choisies = [a for a in catalogue.lister() if a.entree.exists()]
    for a in choisies:
        a.regler()
    catalogue.installer_launcher()
    n, o = sum(a.dans_menu for a in choisies), sum(a.ouvre_avec for a in choisies)
    print(T(f'Launcher et {n} applications dans le menu, {o} dans « Ouvrir avec »', f'Launcher and {n} apps in the menu, {o} in “Open With”'))
catalogue.actualiser_menu()
