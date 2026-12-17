#!/usr/bin/env python3
"""Menu d'applications de Linux. Le choix des applications se fait dans le Launcher (launcher/launcher.py).

Usage : tools/menu.py              met le Launcher dans le menu et actualise les applications déjà choisies
        tools/menu.py --retirer    enlève les applications macOS du menu (le Launcher reste)
"""
import sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent.parent / 'launcher'))
import catalogue

if sys.argv[1:] == ['--retirer']:
    print(catalogue.retirer_tout(), 'applications retirées du menu')
elif sys.argv[1:]:
    sys.exit(__doc__)
else:
    choisies = [a for a in catalogue.lister() if a.entree.exists()]
    for a in choisies:
        a.regler()
    catalogue.installer_launcher()
    print(f'Launcher et {sum(a.dans_menu for a in choisies)} applications dans le menu, {sum(a.ouvre_avec for a in choisies)} dans « Ouvrir avec »')
catalogue.actualiser_menu()
