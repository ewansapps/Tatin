#!/bin/bash
# Construit le mode fenêtres : le module macOS (fenetres.dylib) et le pont Wayland (tools/fenetres).
set -e
cd "$(dirname "$0")"
R=../../apple-binaries/rootfs/opt/openmac
mkdir -p "$R/partage"; rm -f "$R/fenetres.dylib.n"
# fichiers remplacés d'un coup : les applications ouvertes gardent l'ancien
../sdk/cc-mac -O2 -dynamiclib -install_name /opt/openmac/fenetres.dylib -o "$R/fenetres.dylib.n" module.c ../tests/stub/{libSystem,libobjc,CoreFoundation}.tbd
mv "$R/fenetres.dylib.n" "$R/fenetres.dylib"
[ -f pont.c ] || exit 0
G=$(mktemp -d); trap 'rm -rf "$G"' EXIT
W=$(pkg-config --variable=pkgdatadir wayland-protocols)
src=
for p in stable/xdg-shell/xdg-shell staging/cursor-shape/cursor-shape-v1 staging/xdg-activation/xdg-activation-v1 stable/tablet/tablet-v2 unstable/xdg-decoration/xdg-decoration-unstable-v1 unstable/xdg-output/xdg-output-unstable-v1; do
  n=$(basename $p)
  wayland-scanner client-header "$W/$p.xml" "$G/$n.h"; wayland-scanner private-code "$W/$p.xml" "$G/$n.c"; src="$src $G/$n.c"
done
cc -O2 -Wall -Wextra -Wno-unused-parameter -I"$G" -o ../tools/fenetres.n pont.c $src $(pkg-config --cflags --libs wayland-client)
mv ../tools/fenetres.n ../tools/fenetres
