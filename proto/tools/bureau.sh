#!/bin/sh
# Bureau macOS : écran, Dock, Finder, puis les applications données.
# Usage : tools/bureau.sh [-t secondes] [application...]   (défaut : 3600 s, aucune application en plus du Finder)
# Pour arrêter : Ctrl+C, ou fermer la fenêtre de l'écran.
# GPU=1 : Metal pour les applications ; GPU=2 : la carte compose aussi tout le bureau.
# RESOLUTION=2560x1440 : taille de l'écran macOS, retenue (RESOLUTION=defaut : 1920x1080) ;
#   F11 dans la fenêtre : plein écran.
# FOND=/chemin/image.jpg : fond d’écran (JPEG ou PNG), retenu ; FOND=defaut : celui de macOS.
# Pour en ajouter une ensuite, depuis un autre terminal : tools/lancer.sh Dictionary
cd "$(dirname "$0")/.." || exit 1
. tools/langue.sh
t=3600
[ "$1" = "-t" ] && { t=$2; shift 2; }
export OPENMAC_ECRAN=${OPENMAC_ECRAN:-/tmp/openmac-ecran}
# résolution choisie : retenue pour les sessions suivantes (RESOLUTION=defaut : 1920x1080)
R=../apple-binaries/donnees/resolution
case "$RESOLUTION" in
  defaut|default) rm -f "$R" ;;
  [0-9]*x[0-9]*) echo "$RESOLUTION" > "$R" ;;
  ?*) T "RESOLUTION attendue sous la forme 2560x1440 (ou defaut)" "RESOLUTION must look like 2560x1440 (or default)" >&2; exit 1 ;;
esac
# mode fenêtres (tools/app.sh) : taille déjà choisie d'après l'écran de Linux
[ -z "$OPENMAC_RESOLUTION_IMPOSEE" ] && [ -f "$R" ] && export OPENMAC_RESOLUTION=$(cat "$R")
J=/tmp/openmac-session
session= apps= ecran=
# d'abord ce qui lance des applications, puis la session (qui arrête tout), puis l'écran
fin() {
  trap '' INT TERM HUP
  [ -n "$apps" ] && { kill $apps; pkill -P $apps; } 2>/dev/null
  [ -n "$session" ] && { kill $session 2>/dev/null; wait $session; }
  [ -n "$ecran" ] && pkill -P $ecran 2>/dev/null
}
trap fin EXIT
trap 'exit 130' INT TERM HUP
rm -f $J/application.log # sinon on lirait celui de la session précédente
tools/session.sh -t "$t" bureau &
session=$!
if [ -z "$SANS_FENETRE" ]; then ( trap - TERM; tools/ecran "$OPENMAC_ECRAN"; kill $$ ) & ecran=$!; fi
( # les applications attendent que le Dock ait pris son service, puis affiché ses icônes
  trap - EXIT TERM
  i=0; until grep -qs 'enregistrement du service com.apple.dock.server' $J/application.log || [ $i -gt 150 ]; do sleep 1; i=$((i+1)); done
  tools/lancer.sh Finder >"$J/app-Finder.log" 2>&1 &
  sleep 8
  for a in "$@"; do OUVRIR=1 tools/lancer.sh "$a" >"$J/open-$(basename "$a").log" 2>&1; done
  wait ) &
apps=$!
wait $session
session=
