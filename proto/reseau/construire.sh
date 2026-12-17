#!/bin/bash
# Construit le service de noms (reseau/dnssd.c) dans la racine macOS.
set -e
cd "$(dirname "$0")"
D=../../apple-binaries/rootfs/Library/OpenMac
mkdir -p "$D"
../sdk/cc-mac -O1 -o "$D/dnssd" dnssd.c ../tests/stub/libSystem.tbd
echo "installé : $D/dnssd"
