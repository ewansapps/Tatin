#!/bin/bash
# Construit le pilote audio OpenMacAudio.driver et l'installe dans la racine
# macOS (rootfs/Library/Audio/Plug-Ins/HAL), où coreaudiod charge les pilotes.
set -e
cd "$(dirname "$0")"
D=../../apple-binaries/rootfs/Library/Audio/Plug-Ins/HAL/OpenMacAudio.driver
mkdir -p "$D/Contents/MacOS"
../sdk/cc-mac -O2 -bundle -o "$D/Contents/MacOS/OpenMacAudio" OpenMacAudio.c ../tests/stub/libSystem.tbd ../tests/stub/CoreFoundation.tbd
cp Info.plist "$D/Contents/Info.plist"
echo "installé : $D"
