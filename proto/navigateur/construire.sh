#!/bin/bash
# Construit Navigateur.app et l'installe dans /Applications de la racine macOS.
set -e
cd "$(dirname "$0")"
A=../../apple-binaries/rootfs/Applications/Navigateur.app/Contents
mkdir -p "$A/MacOS" "$A/Resources"
../sdk/cc-mac -fobjc-arc -fobjc-runtime=macosx-11.0 -O1 -o "$A/MacOS/Navigateur" navigateur.m ../tests/stub/{libSystem,libobjc,AppKit,Foundation,CoreFoundation}.tbd WebKit.tbd
cp Info.plist "$A/Info.plist"
if [ icone.svg -nt "$A/Resources/Navigateur.icns" ]; then
  T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
  for n in 128 256 512 1024; do rsvg-convert -w $n -h $n icone.svg -o "$T/$n.png"; done
  python3 -I - "$T" "$A/Resources/Navigateur.icns" <<'PY'
import struct, sys
b = b''.join(t + struct.pack('>I', len(d) + 8) + d for t, n in ((b'ic07', 128), (b'ic08', 256), (b'ic09', 512), (b'ic10', 1024)) for d in [open(f'{sys.argv[1]}/{n}.png', 'rb').read()])
open(sys.argv[2], 'wb').write(b'icns' + struct.pack('>I', len(b) + 8) + b)
PY
fi
echo "installé : $A"
