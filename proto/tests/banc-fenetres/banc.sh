# Banc d'essai du mode fenêtres : un Hyprland imbriqué, caché sur un espace spécial, avec souris et clavier virtuels.
# Usage : . tests/banc-fenetres/banc.sh ; banc_ouvrir ; ... ; banc_fermer      (bash, depuis une session Hyprland)
# Les applications macOS y utilisent une copie de la maison (maison-essai), sans le son.
BANC=$(dirname "$(realpath "${BASH_SOURCE[0]}")"); H=${H:-/tmp/openmac-banc}; mkdir -p "$H"
DONNEES=$(realpath "$BANC/../../../apple-binaries/donnees")
mkdir -p "$H/linux"; export OPENMAC_DOSSIER_LINUX=${OPENMAC_DOSSIER_LINUX-$H/linux} # jamais le vrai dossier personnel
export OPENMAC_DOSSIER_MAISON=$DONNEES/maison-essai SON=0 BAVARD=1 GPU=2
cd "$BANC/../.." || return
L=$XDG_RUNTIME_DIR/openmac-fenetres.log.pont
attends() { python3 -c "import time; time.sleep($1)"; }
h() { # jamais la vraie session de l'utilisateur
  local i; i=$(cat $H/inst 2>/dev/null); [ -n "$i" ] && [ "$i" != "$HYPRLAND_INSTANCE_SIGNATURE" ] || { echo "banc : session imbriquée inconnue" >&2; exit 1; }
  hyprctl -i "$i" "$@"; }
banc_ouvrir() {
  [ -d "$OPENMAC_DOSSIER_MAISON" ] || cp -a --reflink=auto "$DONNEES/maison" "$OPENMAC_DOSSIER_MAISON" 2>/dev/null
  for n in vp vk; do wayland-scanner client-header $BANC/$n.xml $H/$n.h; wayland-scanner private-code $BANC/$n.xml $H/$n.c; done
  cc -w -O1 -I$H -o $H/souris $BANC/souris.c $H/vp.c $(pkg-config --cflags --libs wayland-client)
  cc -w -O1 -I$H -o $H/clavier $BANC/clavier.c $H/vk.c $(pkg-config --cflags --libs wayland-client xkbcommon)
  printf '#!/bin/sh\nls $XDG_RUNTIME_DIR | grep "^wayland-[0-9]*$" >%s/avant\nexec env -u HYPRLAND_INSTANCE_SIGNATURE -u DISPLAY HYPRLAND_NO_SD_VARS=1 HYPRLAND_NO_SD_NOTIFY=1 HYPRLAND_NO_SD_TARGET=1 HYPRLAND_NO_CRASHREPORTER=1 setsid Hyprland -c %s/hyprland.lua >%s/log 2>&1\n' $H $BANC $H >$H/lance.sh
  chmod +x $H/lance.sh; ls $XDG_RUNTIME_DIR/hypr >$H/insts
  hyprctl dispatch "hl.dsp.exec_cmd(\"$H/lance.sh\", { workspace = \"special:essaimac silent\" })" >/dev/null; attends 4
  # la session imbriquée : celle qui n'existait pas avant (les dates ne sont pas fiables : l'horloge peut reculer au démarrage)
  ls $XDG_RUNTIME_DIR/hypr | grep -vxFf $H/insts >$H/inst
  ls $XDG_RUNTIME_DIR | grep "^wayland-[0-9]*$" | grep -vxFf $H/avant >$H/ecran
  if [ "$(wc -l <$H/inst)" != 1 ] || [ "$(wc -l <$H/ecran)" != 1 ]; then echo "banc : session imbriquée introuvable, arrêt" >&2; rm -f $H/inst $H/ecran; exit 1; fi
  h output create headless T1 >/dev/null; h dispatch 'hl.dsp.focus({ monitor = "T1" })' >/dev/null
  export WAYLAND_DISPLAY=$(cat $H/ecran)
}
banc_fermer() { # la copie de la maison contient des dossiers en lecture seule (versions enregistrées par macOS)
  h dispatch 'hl.dsp.exit()' >/dev/null; chmod -R u+w "$DONNEES/maison-essai"; rm -rf "$DONNEES/maison-essai"; }
photo() { grim -o T1 $H/$1.png; }
clients() { h clients -j | python3 -c "import json,sys
for c in json.load(sys.stdin): print(c['address'], c['class'], '|', c['title'], '|', c['at'], c['size'], 'flottante' if c['floating'] else 'tuile')"; }
adr() { h clients -j | python3 -c "import json,sys; print([c['address'] for c in json.load(sys.stdin) if '$1' in c['class']][0])"; }
va() { h dispatch "hl.dsp.focus({ window = \"address:$(adr $1)\" })" >/dev/null; attends 1; }
ferme() { h dispatch "hl.dsp.window.close({ window = \"address:$(adr $1)\" })" >/dev/null; }
clavier() { $H/clavier "$@"; }
# souris m x y (dans l'écran T1) d u D U w n s ms
souris() { local O=$(h monitors -j | python3 -c "import json,sys; print([m['x'] for m in json.load(sys.stdin) if m['name']=='T1'][0])"); local a=(); while [ $# -gt 0 ]; do if [ "$1" = m ]; then a+=(m $(($2+O)) $3); shift 3; else a+=("$1"); shift; fi; done; $H/souris $((O+1920)) $(h monitors -j | python3 -c "import json,sys; print(max(m['height'] for m in json.load(sys.stdin)))") "${a[@]}"; }
