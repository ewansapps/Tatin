#!/bin/sh
# Session macOS complète dans openmac : notifyd, tccd, cfprefsd, pboard, launchservicesd et WindowServer
# en arrière-plan,
# puis une application ; tout est arrêté à la fin.
# Usage : tools/session.sh [-t secondes] programme [arguments...]
# Variables : JOURNAUX (dossier des journaux, défaut /tmp/openmac-session),
# VERBOSITE (défaut 1), OPENMAC_ECRAN (écran partagé pour tools/ecran).
# WS_OPTS : options openmac supplémentaires pour WindowServer (ex. "-e CA_NO_ACCEL=1").
# WS_TRACE : adresses à tracer dans WindowServer (OPENMAC_TRACE).
# APP_OPTS : options openmac pour l'application (défaut « -U » : root ; le premier
#   processus root qui s'enregistre fixe la session de WindowServer, comme loginwindow).
# SANS_ACCEL : 1 par défaut (WindowServer ne voit pas d'accélérateur et utilise son
#   compositeur logiciel) ; 0 pour la voie Metal/NVAccel.
cd "$(dirname "$0")/../loader" || exit 1
. ../tools/langue.sh; unset MAC_LANGUES; langue_mac ../../apple-binaries/system
duree=40
[ "$1" = "-t" ] && { duree=$2; shift 2; }
J=${JOURNAUX:-/tmp/openmac-session}
V=${VERBOSITE:-1}
mkdir -p "$J"
ECRAN=$OPENMAC_ECRAN   # écran partagé : pour WindowServer seulement
unset OPENMAC_ECRAN
# Processus openmac de l'utilisateur : ceux qui écoutent sur le pont
# (socket abstrait « openmac/p/<pid> ») et ceux dont la ligne de commande
# commence par « ./openmac ». Un démon qui a appelé dispatch_main() n'a plus
# de thread principal (affiché « zombie », ligne de commande vide) mais vit
# encore ; ses threads bloquent SIGTERM : on finit par SIGKILL.
processus_openmac() {
  { pgrep -u "$(id -u)" -f '^\./openmac '
    ss -xl 2>/dev/null | grep -oE '@openmac/p/[0-9]+' | cut -d/ -f3
  } | sort -u
}
nettoyer() {
  l=$(processus_openmac)
  [ -z "$l" ] && return
  kill $l 2>/dev/null
  sleep 1
  l=$(processus_openmac)
  [ -n "$l" ] && kill -9 $l 2>/dev/null
  sleep 0.5
}
if [ -n "$(processus_openmac)" ]; then
  echo "arrêt des processus openmac restés d'une session précédente…"
  nettoyer
fi
# ménage aussi en cas d'interruption (Ctrl+C, terminal fermé) ; un second
# Ctrl+C pendant le ménage est ignoré, pour ne rien laisser derrière
lanceur= app= resolveur=
menage() { trap '' INT TERM HUP; arreter_son; kill $lanceur $app $resolveur 2>/dev/null; nettoyer; rm -f /dev/shm/openmac.*; }
arreter_son() { # le pont tools/son.py puis son pw-cat :
  # SIGKILL : arrêt immédiat, sans dépendre de leurs signaux
  [ -n "$son" ] || return 0
  local enfants; enfants=$(pgrep -P "$son")
  kill -9 "$son" $enfants 2>/dev/null; son=
}
trap menage EXIT
trap 'echo; echo "interruption : arrêt de la session (quelques secondes)…"; exit 130' INT TERM HUP
rm -f /dev/shm/openmac.*
# journaux des programmes plantés à la session précédente : gardés (10 dernières sessions)
P=$(realpath ../../apple-binaries/donnees)/plantages
plantes=$(grep -al 'openmac\] \*\*\*\|abort : pile' "$J"/*.log 2>/dev/null)
if [ -n "$plantes" ]; then
  d=$P/$(date -r "$J" +%Y-%m-%d_%H-%M-%S); mkdir -p "$d"
  for f in $plantes; do tail -c 2000000 "$f" >"$d/$(basename "$f")"; done
  ls -d "$P"/*/ | head -n -10 | xargs -r rm -rf
fi
rm -f "$J"/*.log
# attend qu'un démon ait publié son service (journal, nom du service)
attendre() {
  i=0
  until grep -q "service $2 publié" "$1" 2>/dev/null; do
    sleep 0.2; i=$((i+1))
    [ $i -gt 300 ] && { echo "délai dépassé pour $2 (voir $1)" >&2; exit 1; }
  done
}
# dossier personnel du Mac, conservé d'une session à l'autre
# (OPENMAC_DOSSIER_MAISON=autre dossier : pour les essais, sans toucher aux vrais documents)
MAISON=${OPENMAC_DOSSIER_MAISON:-$(realpath ../../apple-binaries)/donnees/maison}
# Cartes (Plans, Météo) : geod ne télécharge les ressources filtrées par échelle (styles .styl, icônes) que
# si sa configuration ActivateAllResourceFilters est vraie (sans elle : fond de carte en quadrillage)
python3 -I - "$MAISON/Library/Caches/com.apple.geod/Vault" <<'PY' 2>/dev/null
import os, sqlite3, sys
os.makedirs(sys.argv[1], exist_ok=True)
db = sqlite3.connect(os.path.join(sys.argv[1], 'GEOConfigStore.db'))
for t in ('defaults', 'defaults_xpc', 'defaults_from_companion'):
    db.execute(f'CREATE TABLE IF NOT EXISTS {t} (    rowid INTEGER PRIMARY KEY NOT NULL,    key TEXT NOT NULL,    parent INT REFERENCES {t}(rowid) ON UPDATE CASCADE ON DELETE CASCADE,    type TEXT NOT NULL,    value TEXT,    UNIQUE(key, parent)    )')
db.execute('CREATE TABLE IF NOT EXISTS auto_expire (    key_path TEXT PRIMARY KEY NOT NULL,    expire_time INT,    expire_os_version TEXT    )')
if not db.execute("SELECT 1 FROM defaults WHERE key='root' AND parent=0").fetchone():
    db.execute("INSERT OR IGNORE INTO defaults(rowid,key,parent,type,value) VALUES (0,'root',0,'dict',NULL)")
db.execute("INSERT OR REPLACE INTO defaults(key,parent,type,value) VALUES ('ActivateAllResourceFilters',0,'int','1')")
db.commit()
PY
for d in Desktop Documents Downloads Movies Music Pictures Public Library/Preferences/ByHost Library/Containers \
  "Library/Group Containers" "Library/Application Support" Library/Caches "Library/Saved Application State" \
  "Library/Autosave Information" "Library/Mobile Documents" Library/Fonts Library/Keychains Library/Spelling .Trash; do
  mkdir -p "$MAISON/$d"
done
# noms traduits par le Finder (Desktop -> Bureau…), comme dans un vrai dossier personnel
for d in Desktop Documents Downloads Movies Music Pictures Public Applications; do
  [ -d "$MAISON/$d" ] && [ ! -e "$MAISON/$d/.localized" ] && : >"$MAISON/$d/.localized"
done
# Finder : une nouvelle fenêtre montre le dossier personnel (« Récents » a besoin de Spotlight)
python3 -I - "$MAISON/Library/Preferences/com.apple.finder.plist" <<'PY'
import plistlib, sys
try: d = plistlib.load(open(sys.argv[1], 'rb'))
except FileNotFoundError: d = {}
except Exception: sys.exit()
if 'NewWindowTarget' not in d:
    d.update(NewWindowTarget='PfHm', NewWindowTargetPath='file:///Users/mac/')
    plistlib.dump(d, open(sys.argv[1], 'wb'), fmt=plistlib.FMT_BINARY)
PY
# horloge de la barre de menus : jour et date, sauf réglage déjà présent
python3 -I - "$MAISON/Library/Preferences/com.apple.menuextra.clock.plist" <<'PY'
import plistlib, sys
try: d = plistlib.load(open(sys.argv[1], 'rb'))
except FileNotFoundError: d = {}
except Exception: sys.exit()
if 'ShowDate' not in d:
    d.update(ShowDate=1, ShowDayOfWeek=True)
    plistlib.dump(d, open(sys.argv[1], 'wb'), fmt=plistlib.FMT_BINARY)
PY
# Moniteur d'activité, onglet Énergie : la vue « Applications ces 12 dernières heures » attend sans fin le service
# systemstats d'Apple (il refuse de démarrer sans télémétrie) ; « Toutes les opérations » marche
python3 -I - "$MAISON/Library/Preferences/com.apple.ActivityMonitor.plist" <<'PY'
import plistlib, sys
try: d = plistlib.load(open(sys.argv[1], 'rb'))
except FileNotFoundError: d = {}
except Exception: sys.exit()
if 'ShowCategoryAppsinLast12Hours' not in d:
    d.update(ShowCategoryAppsinLast12Hours=False)
    plistlib.dump(d, open(sys.argv[1], 'wb'), fmt=plistlib.FMT_BINARY)
PY
# Mode fenêtres : le Dock est sur l'écran invisible et prendrait les clics donnés en bas des grandes fenêtres ; on le
# masque pour de bon (délai énorme). Les réglages d'origine sont gardés à part et rendus au bureau complet.
python3 -I - "$MAISON/Library/Preferences/com.apple.dock.plist" "$SANS_FENETRE" <<'PY'
import os, plistlib, sys
f, fenetres = sys.argv[1], bool(sys.argv[2])
try: d = plistlib.load(open(f, 'rb'))
except FileNotFoundError: d = {}
except Exception: sys.exit()
MASQUE, GARDE = {'autohide': True, 'autohide-delay': 1000000.0}, 'openmac-avant'
if fenetres == (GARDE in d): sys.exit()
if fenetres:
    d[GARDE] = {c: d[c] for c in MASQUE if c in d}
    d.update(MASQUE)
else:
    avant = d.pop(GARDE)
    for c in MASQUE: d.pop(c, None)
    d.update(avant)
with open(f + '.n', 'wb') as s: plistlib.dump(d, s, fmt=plistlib.FMT_BINARY)
os.replace(f + '.n', f)
PY
# clavier macOS : la disposition de Linux, sauf choix fait dans Réglages Système
python3 -I ../tools/clavier.py "$MAISON/Library/Preferences/com.apple.HIToolbox.plist" 2>"$J/clavier.log"
# GPU=2 : WindowServer compose l'écran avec la carte (Metal, IOPresentment)
[ "$GPU" = 2 ] && SANS_ACCEL=
# shaders traduits par le pilote Metal, gardés d'une session à l'autre
GPUC=$(realpath ../../apple-binaries/donnees)/gpu; mkdir -p "$GPUC/aircache" "$GPUC/spvcache"
# Fond d'écran : FOND=/chemin/image.jpg (JPEG ou PNG, retenu pour la suite), FOND=defaut pour
# revenir à celui de macOS. Le WallpaperAgent d'Apple affiche DefaultAerial.heic : on lui présente
# un dossier où ce nom désigne l'image voulue (le HEIC 4:4:4 d'Apple sort blanc sans carte graphique).
DON=$(realpath ../../apple-binaries/donnees); FONDS=$DON/fond; WP=$DON/../system/System/Library/Wallpapers/.default
mkdir -p "$FONDS"
if [ "$FOND" = defaut ] || { [ -z "$FOND" ] && [ ! -s "$FONDS/DefaultAerial.heic" ]; }; then cp "$WP/DefaultAerial.jpg" "$FONDS/DefaultAerial.heic"
elif [ -n "$FOND" ]; then
  case $(file -bL --mime-type "$FOND" 2>/dev/null) in
    image/jpeg|image/png) cp "$FOND" "$FONDS/DefaultAerial.heic" ;;
    *) echo "fond d'écran ignoré (il faut une image JPEG ou PNG) : $FOND" >&2 ;;
  esac
fi
# réglages « système » (/Library/Preferences : audio de coreaudiod, écrans de
# WindowServer…) : gardés d'une session à l'autre
PREFS=$(realpath ../../apple-binaries/donnees)/preferences; mkdir -p "$PREFS/Audio"
# base des modules de sécurité (MDS) : écrite par securityd, lue par les applications
MDS=$(realpath ../../apple-binaries/donnees)/mds; mkdir -p "$MDS"
# coreaudiod y laisse un rapport de mesure à chaque arrêt du son : inutile ici
[ -d "$PREFS/Audio" ] && find "$PREFS/Audio" -maxdepth 1 -name 'HAL_IO_perfdata_*.pdj' -delete
export OPENMAC_MAISON=1 OPENMAC_LIER="$MDS:/private/var/db/mds,$FONDS:/System/Library/Wallpapers/.default,$PREFS:/Library/Preferences,$MAISON:/Users/mac,$GPUC/aircache:/Library/GPUBundles/nvmtl/aircache,$GPUC/spvcache:/Library/GPUBundles/nvmtl/spvcache"
# trousseau : sans cette option, macOS voudrait le lier à la puce de sécurité d'un Mac et refuserait de l'ouvrir
[ -e "$PREFS/FeatureFlags/Domain/Security.plist" ] || { mkdir -p "$PREFS/FeatureFlags/Domain"
  python3 -I -c 'import plistlib, sys; plistlib.dump({"ProtectLoginKeychainWithDP": {"Enabled": False}}, open(sys.argv[1], "wb"))' "$PREFS/FeatureFlags/Domain/Security.plist"; }
# Dossier personnel de Linux, sans ses éléments cachés : /Users/mac/Linux (OPENMAC_DOSSIER_LINUX= : non montré)
LINUX=${OPENMAC_DOSSIER_LINUX-$HOME}; rm -f "$J/linux"
case $LINUX in ''|*[,:]*) ;; *) OPENMAC_LIER="$OPENMAC_LIER,~$LINUX:/Users/mac/Linux"; printf %s "$LINUX" >"$J/linux" ;; esac
# Mode fenêtres (tools/app.sh) : dossier partagé entre les applications et tools/fenetres
if [ "$FENETRES" = 1 ]; then
  FEN=${XDG_RUNTIME_DIR:-/tmp}/openmac-fenetres; mkdir -p -m 700 "$FEN"; find "$FEN" -maxdepth 1 -type f -delete
  OPENMAC_LIER="$OPENMAC_LIER,$FEN:/opt/openmac/partage"
fi
echo "démarrage des services macOS (journaux dans $J)…"
../tools/demon.sh com.apple.notifyd -v "$V" >"$J/notifyd.log" 2>&1 &
p1=$!
attendre "$J/notifyd.log" com.apple.system.notification_center
# tccd (autorisations) : sa base est gardée dans apple-binaries/donnees/TCC
TCC=$(realpath ../../apple-binaries)/donnees/TCC
mkdir -p "$TCC"
OPENMAC_LIER="$OPENMAC_LIER,$TCC:/Library/Application Support/com.apple.TCC" \
  ../tools/demon.sh com.apple.tccd.system -v "$V" >"$J/tccd.log" 2>&1 &
p4=$!
attendre "$J/tccd.log" com.apple.tccd.system
../tools/demon.sh com.apple.cfprefsd.xpc.agent -v "$V" >"$J/cfprefsd-agent.log" 2>&1 &
p5=$!
attendre "$J/cfprefsd-agent.log" com.apple.cfprefsd.agent
# avant lsd, qui fait vérifier les signatures des applications par trustd
# noms de sites (à la place de mDNSResponder) ; RESEAU=0 : pas de résolution
[ "${RESEAU:-1}" != 0 ] && { python3 -I ../tools/resolveur.py 2>"$J/resolveur.log" & resolveur=$!; }
../tools/lanceur.py "$J" "$V" 2>"$J/lanceur.log" &
lanceur=$!
# Son : le pilote OpenMacAudio (son/) écrit le mélange de coreaudiod dans le
# tube /tmp/openmac-son ; tools/son (PipeWire, fil temps réel, réserve tampon)
# le joue ; à défaut tools/son.py (pw-cat). SON=0 pour couper ; SON_VOLUME=0..1 ;
# SON_RESERVE=ms d'avance (défaut 30). Coupures notées dans son.log.
son=
if [ "${SON:-1}" != 0 ]; then
  [ -p /tmp/openmac-son ] || { rm -f /tmp/openmac-son; mkfifo -m 600 /tmp/openmac-son; }
  if [ ! -x ../tools/son ] || [ ../tools/son.c -nt ../tools/son ]; then
    cc -O2 -o ../tools/son ../tools/son.c $(pkg-config --cflags --libs libpipewire-0.3 2>/dev/null) -lm 2>>"$J/son.log"
  fi
  if [ -x ../tools/son ]; then
    ../tools/son "${SON_VOLUME:-1}" 2>>"$J/son.log" &
    son=$!
  elif command -v pw-cat >/dev/null; then
    python3 -I ../tools/son.py "${SON_VOLUME:-1}" 2>>"$J/son.log" &
    son=$!
  fi
fi
# lsd (types de fichiers, applications, icônes) : sa base est gardée dans
# apple-binaries/donnees/lsd ; construite au premier lancement (quelques secondes)
LSD=$(realpath ../../apple-binaries)/donnees/lsd
mkdir -p "$LSD/0" "$LSD/T" "$LSD/C"
OPENMAC_LIER="$OPENMAC_LIER,$LSD:/private/var/folders/zz/zyxvpxvq6csfxvn_n0000000000000" \
  ../tools/demon.sh com.apple.lsd -v "$V" >"$J/lsd.log" 2>&1 &
attendre "$J/lsd.log" com.apple.lsd.mapdb
../tools/demon.sh com.apple.pboard -v "$V" >"$J/pboard.log" 2>&1 &
p6=$!
attendre "$J/pboard.log" com.apple.pasteboard.1
../tools/demon.sh com.apple.coreservices.launchservicesd -v "$V" >"$J/launchservicesd.log" 2>&1 &
p3=$!
attendre "$J/launchservicesd.log" com.apple.coreservices.launchservicesd
../tools/trousseau.sh "$MAISON" >"$J/trousseau.log" 2>&1 & # mots de passe (Mail)
echo "démarrage de WindowServer (environ 30 secondes)…"
OPENMAC_TRACE="$WS_TRACE" OPENMAC_ECRAN=$ECRAN OPENMAC_SANS_ACCEL=${SANS_ACCEL-1} OPENMAC_NVRM_LIMITE=-1 ../tools/windowserver.sh -v "$V" $WS_OPTS >"$J/windowserver.log" 2>&1 &
p2=$!
# WindowServer est prêt quand il a publié son service de session
i=0
until grep -q 'service com.apple.windowserver.active publié' "$J/windowserver.log" 2>/dev/null && [ $i -ge 25 ]; do
  sleep 1; i=$((i+1)); [ $i -gt 90 ] && break
done
echo "lancement de l'application ($*) pour $duree secondes ; la fenêtre apparaît après quelques secondes…"
if [ "$1" = bureau ]; then # le Dock d'abord, comme job launchd ; la session dure autant que lui
  OPENMAC_DISKARB=1 ARGS_APP="-AppleLanguages '$MAC_LANGUES' -AppleLocale $MAC_LOCALE" timeout "$duree" ../tools/demon.sh com.apple.Dock -U -v "$V" >"$J/application.log" 2>&1 &
  app=$!
  # horloge, Wi-Fi et Centre de contrôle, à droite de la barre de menus
  (sleep 4; OPENMAC_PAS_DEVANT=1 OPENMAC_DISKARB=1 ARGS_APP="-AppleLanguages '$MAC_LANGUES' -AppleLocale $MAC_LOCALE" exec timeout "$duree" ../tools/demon.sh com.apple.controlcenter -U -v "${CC_V:-$V}" >"$J/controlcenter.log" 2>&1) &
else
  timeout "$duree" ../tools/lancer.sh "$@" >"$J/application.log" 2>&1 &
  app=$!
fi
# en arrière-plan + wait : « timeout » s'isole du terminal (Ctrl+C ne l'atteint
# pas) et le shell ne traite un signal tout de suite que pendant un wait
# WindowServer arrêté (plantage) : plus aucune fenêtre ni application ne peut fonctionner, on termine la session
( while kill -0 $p2 2>/dev/null; do sleep 2; done
  kill $app 2>/dev/null ) &
garde=$!
wait $app
code=$?
if kill -0 $p2 2>/dev/null; then pkill -P $garde; kill $garde 2>/dev/null
else echo "WindowServer s'est arrêté de façon inattendue (voir $J/windowserver.log)"; SAUVEGARDE=3; fi
echo "arrêt de la session…"
kill $lanceur $resolveur 2>/dev/null
arreter_son
sleep "${SAUVEGARDE-10}" # cfprefsd écrit les préférences avec un léger retard
nettoyer
rm -f /dev/shm/openmac.* # sinon gardés en mémoire vive jusqu'à la session suivante
trap - EXIT
echo "application : code $code ; journaux dans $J"
