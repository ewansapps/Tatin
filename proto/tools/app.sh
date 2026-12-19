#!/bin/bash
# Mode fenêtres : lance des applications macOS dont chaque fenêtre est une fenêtre Wayland ordinaire.
# Usage : tools/app.sh TextEdit [GarageBand...]   (noms comme pour tools/lancer.sh)
#         tools/app.sh --fichiers App [fichiers...]  (fichiers de Linux à ouvrir dans l'application)
#         tools/app.sh --demarrer                 (démarre seulement macOS, qui reste ouvert jusqu'à --arret)
#         tools/app.sh --arret                    (ferme la session macOS invisible)
# La première fois, la session macOS démarre en arrière-plan, invisible (30 à 60 s) ; elle sert aux applications
# suivantes et s'arrête 60 s (REPOS=secondes) après la fermeture de la dernière.
# GARDER=1 : ne pas quitter une application dont on ferme la dernière fenêtre. CTRL=control : Ctrl gauche reste
# Contrôle (par défaut : Commande, pour Ctrl+C, Ctrl+V… ; Ctrl droit est toujours Contrôle).
depart=$PWD; cd "$(dirname "$0")/.." || exit 1
. tools/langue.sh
case $1 in --stop) set -- --arret ;; --start) set -- --demarrer ;; --files) shift; set -- --fichiers "$@" ;; esac # options en anglais
D=${XDG_RUNTIME_DIR:-/tmp}; FEN=$D/openmac-fenetres; PID=$D/openmac-fenetres.pid; J=/tmp/openmac-session
# carte graphique : seulement avec une carte NVIDIA et le pilote Metal NullMoth installé (sinon compositeur logiciel)
[ -e /dev/nvidiactl ] && [ -d ../apple-binaries/rootfs/Library/GPUBundles/NVMTLDriver.bundle ] && carte=2 || carte=0
export GPU=${GPU:-$carte} FENETRES=1 OPENMAC_ECRAN=/tmp/openmac-ecran
vivante() { [ -s "$PID" ] && kill -0 "$(cat "$PID")" 2>/dev/null; }
if [ "$1" = --arret ]; then vivante && kill "$(cat "$PID")"; exit 0; fi
dire() { if [ -t 2 ] || [ -n "$SANS_NOTIF" ]; then echo "$2" >&2; else notify-send -a Tatin -i "${ICONE:-computer}" "$1" "$2" 2>/dev/null; echo "$2" >&2; fi; }
[ $# -gt 0 ] || { if [ -n "$FR" ]; then sed -n '2,11s/^# \{0,1\}//p' "$0"; else cat <<'AIDE'
Window mode: opens macOS apps, each of their windows being an ordinary Wayland window.
Usage: tools/app.sh TextEdit [GarageBand...]
       tools/app.sh --files App [files...]     (Linux files to open in the app)
       tools/app.sh --start                    (only starts macOS, which stays open until --stop)
       tools/app.sh --stop                     (quits the invisible macOS session)
The first time, macOS starts in the background (30 to 60 s). It stops 60 s (REPOS=seconds) after the last app closes.
GARDER=1: don't quit an app when its last window closes. CTRL=control: left Ctrl stays Control (by default it acts as
Command, for Ctrl+C, Ctrl+V…; right Ctrl is always Control).
AIDE
  fi; exit 2; }
fichiers=()
if [ "$1" = --fichiers ]; then # chemins pris avant tout : ils peuvent être relatifs au dossier de départ
  app=$2; shift 2; for f in "$@"; do case $f in /*) ;; *) f=$depart/$f ;; esac; fichiers+=("$f"); done; set -- "$app"
fi
[ "$1" = --demarrer ] && { REPOS=0; set -- ; titre=$(T "Démarrage" "Starting"); } || { n=$(basename "$1" .app); titre=$(T "Ouverture de $n" "Opening $n"); }
for f in fenetres/module.c fenetres/partage.h fenetres/pont.c; do
  [ "$f" -nt tools/fenetres ] && { fenetres/construire.sh || exit 1; break; }
done
exec 9>"$PID.verrou"; flock 9 # deux clics rapprochés dans le lanceur : le second attend que macOS soit prêt
i=0
while [ -s "$PID.fin" ] && kill -0 "$(cat "$PID.fin")" 2>/dev/null && [ $i -lt 60 ]; do # session précédente en train de finir
  sleep 0.5; i=$((i+1))
done
bureau=
if ! vivante && pgrep -u "$(id -u)" -f 'tools/bureau\.sh' >/dev/null && pgrep -u "$(id -u)" -f '^\./openmac .*/Dock ' >/dev/null; then bureau=1; fi
if ! vivante && [ -z "$bureau" ]; then # bureau macOS complet déjà ouvert : l'application s'ouvre dedans
  if pgrep -u "$(id -u)" -f '^\./openmac ' >/dev/null; then
    dire "macOS" "$(T "Une session macOS « bureau » est déjà ouverte : ferme-la d'abord." "A macOS desktop session is already open: close it first.")"; exit 1
  fi
  if ../scripts/ubuntu-apparmor.sh --bloque; then
    dire "macOS" "$(T "Ubuntu bloque Tatin (son dossier a peut-être été déplacé). Lance dans un terminal :" "Ubuntu blocks Tatin (its folder may have been moved). Run this in a terminal:") sudo bash $(printf %q "$(realpath ../scripts/ubuntu-apparmor.sh)")"; exit 1
  fi
  dire "$titre" "$(T "Démarrage de macOS en arrière-plan (30 à 60 secondes la première fois)…" "Starting macOS in the background (30 to 60 seconds the first time)…")"
  python3 tools/menu.py --fiches </dev/null >/dev/null 2>&1 9>&- & # nom et icône des fenêtres dans les docks et barres des tâches
  rm -f "$J/application.log" "$OPENMAC_ECRAN" "$PID.pret"
  [ ! -d "$FEN" ] || find "$FEN" -maxdepth 1 -type f -delete # restes d'une session tuée, avant que le pont ne les lise
  export REPOS=${REPOS:-60}
  # écran macOS aussi grand que celui de Linux (une fenêtre macOS ne peut pas le dépasser) ; RESOLUTION=LxH pour l'imposer
  # écran de Linux agrandi (125 %…) : macOS en Retina (échelle 2), avec deux fois plus de pixels ; RETINA=0 pour s'en passer
  if [ -z "$RESOLUTION" ] && e=$(timeout 5 tools/fenetres --ecran $RETINA 2>/dev/null) && [ -n "$e" ]; then
    export OPENMAC_RESOLUTION=${e% *} OPENMAC_ECHELLE=${e#* } OPENMAC_RESOLUTION_IMPOSEE=1
  fi
  setsid bash -c '
    P=$1; echo $$ >"$P"
    SANS_FENETRE=1 setsid tools/bureau.sh -t 864000 >"$2" 2>&1 & b=$!
    f=
    fin() { trap "" INT TERM HUP; rm -f "$P.pret"; mv "$P" "$P.fin"; kill $f $b 2>/dev/null; wait $b; rm -f "$P.fin"; }
    trap "fin; exit" INT TERM HUP
    tools/fenetres "$3" "$OPENMAC_ECRAN" "${REPOS:-60}" 2>"$2.pont" & f=$!
    wait -n $f $b
    grep -qs "WindowServer s.est arrêté" "$2" && notify-send -a Tatin -i computer "$4" "$5" 2>/dev/null
    fin' openmac-fenetres "$PID" "$D/openmac-fenetres.log" "$FEN" "$(T "macOS s’est arrêté" "macOS Has Stopped")" \
    "$(T "Un problème interne a fermé macOS et ses applications. Relance une application pour le redémarrer." "An internal problem closed macOS and its apps. Open an app to start it again.")" </dev/null >/dev/null 2>&1 9>&- &
  i=0
  until grep -qs 'enregistrement du service com.apple.dock.server' "$J/application.log"; do
    sleep 1; i=$((i+1)); [ $i -gt 4 ] && ! vivante && { dire "macOS" "$(T "Échec du démarrage (voir $D/openmac-fenetres.log)" "macOS failed to start (see $D/openmac-fenetres.log)")"; exit 1; }
    [ $i -gt 150 ] && { dire "macOS" "$(T "Démarrage trop long." "macOS took too long to start.")"; exit 1; }
  done
  sleep 4
  vivante && echo "$REPOS" >"$PID.pret" # prêt ; secondes avant l'arrêt automatique (0 : jamais)
fi
exec 9>&-
macs=()
if [ ${#fichiers[@]} -gt 0 ]; then # fichiers de Linux -> chemins macOS (copie dans Téléchargements si hors du dossier personnel)
  mapfile -d '' -t macs < <(python3 -I tools/fichiers.py "${fichiers[@]}" 2>"$J/fichiers.log")
  while IFS= read -r m; do dire "macOS" "$m"; done <"$J/fichiers.log"
  [ ${#macs[@]} -gt 0 ] || exit 1
  touch "$FEN/ouvre" 2>/dev/null
fi
for a in "$@"; do
  nom=$(basename "$a" .app); motif="^\./openmac .*/$nom\.app/Contents/MacOS/"
  avant=$(pgrep -u "$(id -u)" -f "$motif" | head -1)
  OUVRIR=1 timeout 60 tools/lancer.sh "$a" "${macs[@]}" >"$J/open-$(basename "$a").log" 2>&1 || { dire "macOS" "$(T "Échec de l'ouverture de $nom (voir $J)" "Couldn't open $nom (see $J)")"; exit 1; }
  # application en train de quitter : elle a reçu la demande et l'emporte avec elle ; la refaire une fois
  [ -n "$avant" ] && ( i=0
    while kill -0 "$avant" 2>/dev/null; do sleep 0.2; i=$((i+1)); [ $i -gt 15 ] && exit; done
    sleep 0.5; pgrep -u "$(id -u)" -f "$motif" >/dev/null || ! vivante ||
      OUVRIR=1 timeout 60 tools/lancer.sh "$a" "${macs[@]}" >"$J/open-$(basename "$a").log" 2>&1 ) </dev/null >/dev/null 2>&1 &
done
