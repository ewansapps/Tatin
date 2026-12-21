#!/usr/bin/env python3
"""Lancement à la demande, comme launchd : quand un programme macOS cherche un
service absent, le chargeur (loader/launchd.c) envoie son nom ici ; si le
service est connu, le vrai programme d'Apple est démarré dans openmac et la
réponse « 1 » part dès que le service est publié. Lancé par session.sh."""
import struct
import glob, os, plistlib, re, socket, subprocess, sys, threading, time

ICI = os.path.dirname(os.path.abspath(__file__))
SYS = os.path.realpath(ICI + '/../../apple-binaries/system')
JOURNAUX, VERB = sys.argv[1], sys.argv[2]
F = '/System/Library/'
XPC = {  # services XPC embarqués dans les frameworks
    'com.apple.appkit.xpc.openAndSavePanelService': F + 'Frameworks/AppKit.framework/Versions/C/XPCServices/com.apple.appkit.xpc.openAndSavePanelService.xpc',
    'com.apple.extensionkitservice': F + 'Frameworks/ExtensionFoundation.framework/Versions/A/XPCServices/extensionkitservice.xpc',
    'com.apple.audio.Core-Audio-Driver-Service': F + 'Frameworks/CoreAudio.framework/Versions/A/XPCServices/com.apple.audio.Core-Audio-Driver-Service.xpc',
    'com.apple.coremedia.videodecoder': F + 'Frameworks/VideoToolbox.framework/Versions/A/XPCServices/VTDecoderXPCService.xpc',
    'com.apple.MTLCompilerService': F + 'Frameworks/Metal.framework/Versions/A/XPCServices/MTLCompilerService.xpc',  # shaders Metal compilés à la volée (Plans)
    'com.apple.geod': F + 'PrivateFrameworks/GeoServices.framework/Versions/A/XPCServices/com.apple.geod.xpc',  # cartes, recherche de lieux (Météo)
    'com.apple.ViewBridgeAuxiliary': F + 'PrivateFrameworks/ViewBridge.framework/Versions/A/XPCServices/ViewBridgeAuxiliary.xpc',
    # Mail : ajout de comptes, mise à niveau de la base, aides
    'com.apple.email.AccountsUISupportService': F + 'PrivateFrameworks/AccountsUISupport.framework/Versions/A/XPCServices/AccountsUISupportService.xpc',
    'com.apple.MailMigratorService': F + 'PrivateFrameworks/Mail.framework/Versions/A/XPCServices/com.apple.MailMigratorService.xpc',
    'com.apple.MailServiceAgent': F + 'PrivateFrameworks/MailService.framework/Versions/A/XPCServices/com.apple.MailServiceAgent.xpc',
    'com.apple.hiservices-xpcservice': F + 'Frameworks/ApplicationServices.framework/Versions/A/Frameworks/HIServices.framework/Versions/A/XPCServices/com.apple.hiservices-xpcservice.xpc',
}
# WebKit (dans le cryptex) : pages, réseau, carte graphique, un exemplaire par usage
WEBKIT = F + 'Frameworks/WebKit.framework/Versions/A/XPCServices/'
XPC.update({f'com.apple.WebKit.{n}': f'{WEBKIT}com.apple.WebKit.{n}.xpc' for n in ('GPU', 'Networking', 'WebContent', 'WebContent.CaptivePortal', 'WebContent.EnhancedSecurity')})
def info_xpc(nom):
    racine = os.path.realpath(ICI + '/../../apple-binaries/cryptex') if XPC[nom].startswith(WEBKIT) else SYS
    return plistlib.load(open(f'{racine}{XPC[nom]}/Contents/Info.plist', 'rb'))
# démons et agents lancés d'après leur plist launchd (tools/demon.sh)
DEMONS = {'com.apple.trustd': 'com.apple.trustd',
          'com.apple.SecurityServer': 'com.apple.securityd',  # trousseau, modules de certificats (MDS)
          # sorties audio des lecteurs (AVSampleBufferAudioRenderer : son des vidéos par morceaux, YouTube)
          **{f'com.apple.coremedia.{n}.xpc': 'com.apple.audiomxd' for n in ('routingcontext', 'routediscoverer', 'systemcontroller', 'volumecontroller', 'endpointuiagent')},
          # applications Mac Catalyst (Météo, Bourse…) : écrans et contexte de l'appareil pour UIKit
          **{n: 'com.apple.uikitsystemapp' for n in ('com.apple.frontboard.systemappservices', 'com.apple.UIKit.KeyboardManagement.hosted', 'com.apple.UIKit.statusbarserver')},
          'com.apple.runningboard': 'com.apple.runningboardd',
          'com.apple.sysmond': 'com.apple.sysmond',  # Moniteur d'activité, top (loader/activite.c)
          # trousseau moderne : mots de passe des comptes (secd)
          **{n: 'com.apple.secd' for n in ('com.apple.securityd.xpc', 'com.apple.securityd.general')},
          'com.apple.email.maild': 'com.apple.email.maild',  # messages de Mail
          **{f'com.apple.accountsd.{n}': 'com.apple.accountsd' for n in ('accountmanager', 'oauthsigner')},  # comptes Internet
          'com.apple.containermanagerd': 'com.apple.containermanagerd',
          # Spotlight des applications : index de leur contenu (Mail, Notes…) et recherche ; même uid qu'elles, sinon il refuse
          **{n: 'com.apple.corespotlightd' for n in ('com.apple.spotlight.IndexAgent', 'com.apple.spotlight.SearchAgent')},
          'com.apple.audio.audiohald': 'com.apple.audio.coreaudiod',
          'com.apple.audio.coreaudiod': 'com.apple.audio.coreaudiod',
          'com.apple.audio.AudioComponentRegistrar': 'com.apple.audio.AudioComponentRegistrar',
          'com.apple.audio.AudioComponentPrefs': 'com.apple.audio.AudioComponentRegistrar',
          'com.apple.wallpaper': 'com.apple.wallpaper',
          'com.apple.coreservices.appleevents': 'com.apple.coreservices.appleevents',
          'com.apple.quicklook.ThumbnailsAgent': 'com.apple.quicklook.ThumbnailsAgent',
          'com.apple.CoreServices.coreservicesd': 'com.apple.coreservicesd',
          'com.apple.distributed_notifications@Uv3': 'com.apple.distnoted.xpc.agent',
          'com.apple.distributed_notifications@0v3': 'com.apple.distnoted.xpc.daemon',  # sans lui, l'agent plante au démarrage
          'com.apple.FileCoordination': 'com.apple.FileCoordination',
          'com.apple.iconservices': 'com.apple.iconservices.iconservicesagent',
          'com.apple.iconservices.store': 'com.apple.iconservices.iconservicesd',
          'com.apple.coreservices.sharedfilelistd.xpc': 'com.apple.coreservices.sharedfilelistd'}
# CoreImage sans OpenCL « processeur » (son compilateur, cvms, ne marche pas ici) :
# sinon les icônes de dossiers et de disques sortent vides
OPTIONS = {'com.apple.iconservices.iconservicesagent': ['-e', 'CI_ENABLE_CL_CPU=0']}
# au nom de l'utilisateur, comme sur un Mac : en administrateur, accountsd rangerait les mots de passe dans le trousseau
# du système, qui n'existe pas
UTILISATEUR = {'com.apple.accountsd', 'com.apple.secd'}
# coreaudiod : pas de Bluetooth ici ; son pilote audio Bluetooth plante sans bluetoothd
CACHER = {'com.apple.audio.coreaudiod': 'BTAudioHALPlugin.driver'}
# programme Linux qui lance le service et le relie au bureau
RELAIS = {'com.apple.usernotifications.listener': [ICI + '/notifications.py']}
SPELL = F + 'Services/AppleSpell.service/Contents/MacOS/AppleSpell'
verrou, etats = threading.Lock(), {}

def publie(nom):
    s = socket.socket(socket.AF_UNIX)
    try:
        s.connect(b'\0' + b'openmac/s/' + nom.encode()); s.recv(8); return True
    except OSError: return False
    finally: s.close()

def commande(nom):
    """(services à déclarer, options, programme) ou None"""
    if nom in XPC:
        info = info_xpc(nom)
        props = ';'.join([nom] + [f"{k}=" + (f'b{int(v)}' if isinstance(v, bool) else f's{v}')
                                  for k, v in info['XPCService'].items() if isinstance(v, (bool, str))])
        return [nom], ['-e', 'XPC_SERVICE_NAME=' + nom], f"{XPC[nom]}/Contents/MacOS/{info['CFBundleExecutable']}", props
    if nom == 'com.apple.midiserver':  # serveur MIDI (agent sans plist launchd dans macOS 26)
        return [nom, 'com.apple.midiserver.io'], ['-e', 'XPC_SERVICE_NAME=' + nom], F + 'Frameworks/CoreMIDI.framework/MIDIServer'
    if nom == 'com.apple.dnssd.service' and os.environ.get('RESEAU') != '0':  # noms de sites pour NSURLSession (reseau/dnssd.c)
        return [nom], ['-e', 'XPC_SERVICE_NAME=' + nom], '/Library/OpenMac/dnssd'
    if nom == 'com.apple.xpc.activity.unmanaged':  # tâches de fond des applications (taches/taches.c)
        return [nom], ['-e', 'XPC_SERVICE_NAME=' + nom], '/Library/OpenMac/taches'
    if nom == 'com.apple.usernotifications.listener':  # notifications, montrées par le bureau Linux (notifications/service.m)
        return [nom], ['-e', 'XPC_SERVICE_NAME=' + nom], '/Library/OpenMac/notifications'
    if re.fullmatch(r'\S+-xpc \(Apple\)_OpenStep', nom):
        return [nom], ['-e', 'XPC_SERVICE_NAME=com.apple.applespell'], SPELL
    return None

def assurer(nom):
    inst = ''
    if '#' in nom:  # exemplaire d'un service XPC à exemplaires multiples
        nom, inst = nom.split('#', 1)
        if nom not in XPC or not re.fullmatch('[0-9a-f]{32}', inst) or not info_xpc(nom)['XPCService'].get('_MultipleInstances'):
            return False
    with verrou:
        cle = DEMONS.get(nom, nom) + ('#' + inst if inst else '')
        e = etats.get(cle)
        if not e and nom in DEMONS:
            log = open(f'{JOURNAUX}/svc-{DEMONS[nom]}.log', 'ab')
            e = etats[cle] = subprocess.Popen([ICI + '/demon.sh', DEMONS[nom], *([] if DEMONS[nom] in UTILISATEUR else ['-U']), '-v', os.environ.get('SVC_V', VERB), *OPTIONS.get(DEMONS[nom], [])], stdout=log, stderr=log,
                                                 env={**os.environ, 'OPENMAC_DISKARB': '1', 'OPENMAC_CACHER': CACHER.get(DEMONS[nom], ''), **({'OPENMAC_TRACE': os.environ['TRACE_RB'], 'OPENMAC_TRACE_DUMP': os.environ.get('TRACE_DUMP', ''), 'OPENMAC_TRACE_RDX': '1'} if nom == 'com.apple.runningboard' and os.environ.get('TRACE_RB') else {}), **({'OPENMAC_PAS_DEVANT': '1'} if nom == 'com.apple.wallpaper' else {}), **({'OPENMAC_TRACE': os.environ['TRACE_D'], 'OPENMAC_TRACE_OBJ': '1'} if os.environ.get('TRACE_D') and DEMONS[nom] == os.environ.get('TRACE_NOM') else {}), **({'OPENMAC_OSLOG_TOUT': os.environ['TOUT_SVC']} if os.environ.get('TOUT_SVC') and DEMONS[nom] == os.environ.get('TOUT_NOM') else {})})
        elif not e:
            c = commande(nom)
            if not c: return False
            log = open(f"{JOURNAUX}/svc-{re.sub('[^A-Za-z0-9.-]', '_', nom)}{'-' + inst[:8] if inst else ''}.log", 'ab')
            e = etats[cle] = subprocess.Popen(
                [*RELAIS.get(nom, []), './openmac', '-U', '-v', VERB, *c[1], '-r', '../../apple-binaries/rootfs', c[2],
                 '-NSAutomaticInlinePredictionEnabled', 'NO', '-NSNavLastRootDirectory', '/Users/mac/Documents', '-AppleLanguages', os.environ.get('MAC_LANGUES', '(en-US)'), '-AppleLocale', os.environ.get('MAC_LOCALE', 'en_US')],
                cwd=ICI + '/../loader', stdout=log, stderr=log, env={**os.environ, 'OPENMAC_TRACE': os.environ.get('TRACE_SVC', ''), 'OPENMAC_TRACE_OBJ': '1' if os.environ.get('TRACE_SVC') else '', 'OPENMAC_SERVICES': ','.join(c[0]), 'OPENMAC_XPC_INSTANCE': inst, **({'OPENMAC_ENV_APP': 'OPENMAC_AUXILIAIRE=1' + GREFFE} if GREFFE and nom == PANNEAUX else {}), **({'OPENMAC_XPC': c[3]} if c[3:] else {}), **({'OPENMAC_OSLOG_TOUT': os.environ['TOUT_SVC']} if os.environ.get('TOUT_SVC') and nom == os.environ.get('TOUT_NOM') else {})})
    for _ in range(100):
        if publie(nom + ('#' + inst if inst else '')): return True
        if e.poll() is not None:
            with verrou: etats.pop(cle, None)  # mort : nouvel essai à la prochaine demande
            return False
        time.sleep(.05)
    return False

# FENETRES=1 (tools/app.sh) : module chargé dans chaque application, qui montre ses fenêtres une à une à Linux
GREFFE = '\nDYLD_INSERT_LIBRARIES=/opt/openmac/fenetres.dylib' + ('\nOPENMAC_RETINA=' + os.environ.get('OPENMAC_RESOLUTION', '') if os.environ.get('OPENMAC_ECHELLE') == '2' else '') if os.environ.get('FENETRES') == '1' else ''
# Ouvrir et Enregistrer vivent dans leur propre programme : le module y montre leurs menus
PANNEAUX = 'com.apple.appkit.xpc.openAndSavePanelService'

def lancer_app(prog, label, bundle):
    """Application demandée par runningboardd (clic dans le Dock…) : son pid, ou 0."""
    if not re.fullmatch(r'(/System/(Applications|Library/CoreServices)|/Applications|/Users/mac/Applications)/[^\0]+\.app/Contents/MacOS/[^/]+', prog) or '/../' in prog: return 0
    log = open(f"{JOURNAUX}/app-{os.path.basename(prog)}.log", 'wb')
    e = subprocess.Popen([ICI + '/lancer.sh', prog], stdout=log, stderr=log, stdin=subprocess.DEVNULL,
                         env={**os.environ, 'OUVRIR': '', 'OPENMAC_ENV_APP': f'XPC_SERVICE_NAME={label}\n__CFBundleIdentifier={bundle}' + GREFFE})
    return attendre_pont(e)

def attendre_pont(e):
    for _ in range(200):  # prêt quand son pont écoute
        with socket.socket(socket.AF_UNIX) as t:
            try: t.connect(b'\0openmac/p/%d' % e.pid); break
            except OSError: pass
        if e.poll() is not None: return 0
        time.sleep(.02)
    threading.Thread(target=e.wait, daemon=True).start()
    return e.pid

def xpc(b, p=0, t=0xf000):
    """(valeur, position suivante) d'un objet XPC sérialisé de type t"""
    u = lambda q: struct.unpack_from('<I', b, q)[0]
    if t == 0x1000: return None, p
    if t == 0x2000: return bool(u(p)), p + 4
    if t in (0x3000, 0x4000): return struct.unpack_from('<q', b, p)[0], p + 8
    if t in (0x5000, 0x7000): return 0, p + 8
    if t == 0xa000: return b[p:p + 16], p + 16
    if t in (0x8000, 0x9000):
        n = u(p); d = b[p + 4:p + 4 + n]
        return (d.rstrip(b'\0').decode(errors='replace') if t == 0x9000 else d), p + 4 + (n + 3 & ~3)
    if t == 0xe000:
        r, n, p = [], u(p + 4), p + 8
        for _ in range(n): v, p = xpc(b, p + 4, u(p)); r.append(v)
        return r, p
    if t != 0xf000: raise ValueError(hex(t))
    r, n, p = {}, u(p + 4), p + 8
    for _ in range(n):
        f = b.index(b'\0', p); k = b[p:f].decode(); p += (f - p + 4) & ~3
        r[k], p = xpc(b, p + 4, u(p))
    return r, p

plantees = {}  # extensions mortes aussitôt lancées : programme -> nombre de fois

def surveiller_ext(e, prog, debut):
    if e.wait() and time.time() - debut < 20: plantees[prog] = plantees.get(prog, 0) + 1

def lancer_ext(prog, fichier):
    """Extension (.appex) demandée par runningboardd ; `fichier` : son dictionnaire XPCService.
    EXTENSIONS=0 pour les désactiver."""
    if os.environ.get('EXTENSIONS') == '0': return 0
    if not re.fullmatch(r'/System/[^\0\n]+\.appex/Contents/MacOS/[^/]+', prog) or '/../' in prog: return 0
    if plantees.get(prog, 0) >= 2: return 0  # WallpaperAerials… : relancée sans fin sinon
    if not re.fullmatch(r'/dev/shm/openmac\.ext\.\d+\.\d+', fichier): return 0
    d = xpc(open(fichier, 'rb').read())[0]
    services = d.get('_ManagedBy_Services') or []
    try: ident = plistlib.load(open(f"{SYS}{prog.split('/MacOS/')[0]}/Info.plist", 'rb'))['CFBundleIdentifier']
    except Exception: ident = min(services, key=len)  # Info.plist illisible pour Python
    env = {'XPC_SERVICE_NAME': ident, **d.get('EnvironmentVariables', {})}
    log = open(f"{JOURNAUX}/ext-{os.path.basename(prog)}.log", 'ab')
    e = subprocess.Popen(['./openmac', '-U', '-v', os.environ.get('EXT_V', VERB), '-r', '../../apple-binaries/rootfs', prog, *d.get('ProgramArguments', [prog])[1:], '-AppleLanguages', os.environ.get('MAC_LANGUES', '(en-US)'), '-AppleLocale', os.environ.get('MAC_LOCALE', 'en_US')],
                         cwd=ICI + '/../loader', stdout=log, stderr=log, stdin=subprocess.DEVNULL,
                         env={**os.environ, 'OPENMAC_DISKARB': '1', 'OPENMAC_PAS_DEVANT': '1', 'OPENMAC_SERVICES': ','.join(services), 'OPENMAC_XPC': ident, 'OPENMAC_XPC_BRUT': fichier,
                              'OPENMAC_ENV_APP': '\n'.join(f'{k}={v}' for k, v in env.items())})
    threading.Thread(target=surveiller_ext, args=(e, prog, time.time()), daemon=True).start()
    return attendre_pont(e)

def servir(c):
    with c:
        if struct.unpack('3i', c.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))[1] != os.getuid(): return
        nom = c.recv(2048).decode(errors='replace')
        if nom.startswith('app\n'):
            try: r = lancer_app(*nom.split('\n')[1:4])
            except Exception as x: print(nom, x, file=sys.stderr); r = 0
            return c.sendall(b'%d' % r)
        if nom.startswith('ext\n'):
            try: r = lancer_ext(*nom.split('\n')[1:3])
            except Exception as x: print(nom, repr(x), file=sys.stderr); r = 0
            return c.sendall(b'%d' % r)
        try: ok = assurer(nom)
        except Exception as x: print(nom, x, file=sys.stderr); ok = False
        c.sendall(b'1' if ok else b'0')

s = socket.socket(socket.AF_UNIX)
s.bind(b'\0openmac/l/lanceur'); s.listen(32)
while True: threading.Thread(target=servir, args=(s.accept()[0],), daemon=True).start()
