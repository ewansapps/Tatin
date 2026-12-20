#!/bin/bash
# Compile les programmes de test macOS et les installe dans /opt/tests de la racine macOS.
# Usage : tests/construire.sh            (tous)
#         tests/construire.sh fichier.c  (un seul, même hors de ce dossier)
set -e
[ $# = 0 ] || set -- "$(realpath "$1")"
cd "$(dirname "$0")"
[ $# = 0 ] && set -- *.c
D=../../apple-binaries/rootfs/opt/tests; mkdir -p "$D"
for f in "$@"; do
  n=$(basename "$f" .c)
  case $n in # bibliothèques d'Apple chargées en plus de libSystem
    cfrunloop|enumere|fluxhttps) l=CoreFoundation ;;
    clavier) l="HIToolbox CoreFoundation" ;;
    gpuw) l=GPUWrangler ;;
    injecteur) l="CoreFoundation CoreGraphics" ;;
    iokit) l="IOKit CoreFoundation" ;;
    iosurf) l=IOSurface ;;
    surface) l="CoreFoundation IOSurface" ;;
    metal|metalfill) l="CoreFoundation Metal libobjc" ;;
    metalfen) l="libobjc AppKit CoreFoundation Metal" ;;
    bootstrap|dispatch|fiche|fichechemin|hello|jeton|kq|machmsg|mainq|pont|psynch|psynch2|reserve|sources|threads|threads_noprint|xpcerr|xpcpipe) l= ;;
    *) l="libobjc AppKit" ;;
  esac
  ../sdk/cc-mac -O1 -o "$D/$n.n" "$f" stub/libSystem.tbd $(printf 'stub/%s.tbd ' $l | grep -v '/\.tbd')
  mv "$D/$n.n" "$D/$n"
done
echo "installé : $# programme(s) de test"
