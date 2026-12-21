#!/usr/bin/env python3
"""Notifications des applications macOS sur le bureau Linux (org.freedesktop.Notifications).

Usage (tools/lanceur.py) : tools/notifications.py COMMANDE...
COMMANDE lance notifications/service.m dans openmac ; les deux s'échangent une ligne JSON par message (format décrit
dans service.m). S'arrête avec lui.
"""
import html, json, os, shlex, subprocess, sys, threading, time
from pathlib import Path
import gi
from gi.repository import Gio, GLib
sys.path.insert(0, str(Path(__file__).resolve().parent.parent / 'launcher'))
from langue import T

NOM, CHEMIN = 'org.freedesktop.Notifications', '/org/freedesktop/Notifications'
FICHES = Path(GLib.get_user_data_dir()) / 'applications'
service = subprocess.Popen(sys.argv[1:], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
boucle = GLib.MainLoop()
numeros, cles = {}, {}  # (application, identifiant Apple) -> numéro Linux, et l'inverse
bus = capacites = None

def fiche(app):
    """(nom, commande d'ouverture) d'après l'entrée du menu Linux (launcher/catalogue.py)"""
    k = GLib.KeyFile()
    try:
        k.load_from_file(str(FICHES / f'openmac-{app}.desktop'), GLib.KeyFileFlags.NONE)
        c = [m for m in shlex.split(k.get_string('Desktop Entry', 'Exec')) if not m.startswith('%')]
        return k.get_locale_string('Desktop Entry', 'Name', None).removesuffix(' (macOS)'), c
    except GLib.Error:
        return app, None

def appeler(methode, arguments, retour):
    return bus.call_sync(NOM, CHEMIN, NOM, methode, arguments, retour and GLib.VariantType(retour), Gio.DBusCallFlags.NONE, 5000, None)

def notifier(app, remplace, titre, corps, actions, niveau=1):
    global capacites
    if capacites is None:
        capacites = appeler('GetCapabilities', None, '(as)').unpack()[0]
    nom = fiche(app)[0]
    indices = {'desktop-entry': GLib.Variant('s', f'openmac-{app}'), 'urgency': GLib.Variant('y', {0: 0, 3: 2}.get(niveau, 1))}
    if 'body-markup' in capacites:
        corps = [html.escape(c, quote=False) for c in corps]
        if len(corps) > 1: corps[0] = f'<b>{corps[0]}</b>'
    if 'actions' not in capacites: actions = []
    return appeler('Notify', GLib.Variant('(susssasa{sv}i)', (nom, remplace, f'openmac-{app}', titre or nom, '\n'.join(corps),
                   actions, indices, -1)), '(u)').unpack()[0]

MAX, PAUSE = 5, 10  # au-delà de MAX notifications d'une application sans PAUSE secondes de calme, une seule pour les suivantes
rafales = {}  # application -> [dernière, nombre, numéro Linux du résumé]
def montrer(d):
    app, cle = d['app'], (d['app'], d['id'])
    ouvrir_ = ['default', T('Ouvrir', 'Open')]
    if cle not in numeros:
        r = rafales.setdefault(app, [0, 0, 0])
        if time.monotonic() - r[0] > PAUSE: r[1:] = 0, 0
        r[0], r[1] = time.monotonic(), r[1] + 1
        if r[1] > MAX:
            n = r[1] - MAX
            cles.pop(r[2], None)
            r[2] = notifier(app, r[2], '', [T(f"et {n} autre{'s' * (n > 1)} notification{'s' * (n > 1)}", f"and {n} more notification{'s' * (n > 1)}")], ouvrir_)
            cles[r[2]] = app, None
            return
    actions = ouvrir_ + [x for ident, titre in d['actions'] for x in ('mac:' + ident, titre)]
    n = notifier(app, numeros.get(cle, 0), d['titre'], [x for x in (d['soustitre'], d['corps']) if x], actions, d['niveau'])
    numeros[cle], cles[n] = n, cle

def oublier(cle):
    n = numeros.pop(cle, None)
    cles.pop(n, None)
    return n

def retirer(d):
    n = oublier((d['app'], d['id']))
    if n: appeler('CloseNotification', GLib.Variant('(u)', (n,)), None)

PARTAGE = Path(os.environ.get('XDG_RUNTIME_DIR', '/tmp')) / 'openmac-fenetres'
jeton = None
def ouvrir(d):
    """L'application au premier plan (relancée si elle est fermée)"""
    global jeton
    app, j, jeton = d['app'], jeton, None
    commande = fiche(app)[1]
    if not commande: return
    def fil():
        subprocess.run(commande, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, start_new_session=True)
        if not PARTAGE.is_dir(): return
        tmp = PARTAGE / 'active.n'
        tmp.write_text(f"{app}\n{j or ''}\n"); tmp.rename(PARTAGE / 'active')  # lu par fenetres/pont.c
        if 'HYPRLAND_INSTANCE_SIGNATURE' in os.environ: time.sleep(.5); devant_hyprland(app)
    threading.Thread(target=fil, daemon=True).start()

def devant_hyprland(app):
    """Hyprland ignore ces demandes par défaut (misc:focus_on_activate) ; ici, l'utilisateur vient de cliquer"""
    try:
        if (PARTAGE / 'devant').read_text() == app: return
    except OSError: pass
    try:
        l = json.loads(subprocess.run(['hyprctl', 'clients', '-j'], capture_output=True, timeout=3).stdout)
        a = min((c for c in l if c['class'] == 'openmac-' + app), key=lambda c: c['focusHistoryID'])['address']
        for dispatch in (f'hl.dsp.focus({{ window = "address:{a}" }})',), ('focuswindow', f'address:{a}'):  # 0.5x en Lua ; avant
            if subprocess.run(['hyprctl', 'dispatch', *dispatch], capture_output=True, timeout=3).stdout.strip() == b'ok': break
    except (OSError, ValueError, subprocess.TimeoutExpired): pass

def traiter(ligne):
    try:
        d = json.loads(ligne)
        {'montrer': montrer, 'retirer': retirer, 'ouvrir': ouvrir}[d['op']](d)
    except GLib.Error as e: print('bureau Linux :', e.message, file=sys.stderr, flush=True)
    except Exception as e: print(repr(e), file=sys.stderr, flush=True)

def lire():
    for ligne in service.stdout: GLib.idle_add(traiter, ligne)
    GLib.idle_add(boucle.quit)

def signal(_c, _e, _o, _i, nom, arguments):
    global jeton
    n, v = arguments.unpack()
    if nom == 'ActivationToken': jeton = v
    if n not in cles: return
    app, ident = cles[n]
    if ident is None:  # résumé d'une rafale
        if nom == 'ActionInvoked': ouvrir({'app': app})
        elif nom == 'NotificationClosed':
            cles.pop(n)
            rafales[app][2] = 0
        return
    if nom == 'ActionInvoked': action = 'defaut' if v == 'default' else v.removeprefix('mac:')
    elif nom == 'NotificationClosed':
        oublier((app, ident))
        if v != 2: return  # 2 : écartée par l'utilisateur ; sinon expirée, elle reste « livrée » pour macOS
        action = 'fermer'
    else: return
    try:
        service.stdin.write(json.dumps({'app': app, 'id': ident, 'action': action}).encode() + b'\n')
        service.stdin.flush()
    except OSError: pass

try:
    bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)
    bus.signal_subscribe(NOM, NOM, None, CHEMIN, None, Gio.DBusSignalFlags.NONE, signal)
except GLib.Error as e:
    print('bus de session absent :', e.message, file=sys.stderr, flush=True)
    traiter = lambda ligne: None
threading.Thread(target=lire, daemon=True).start()
boucle.run()
