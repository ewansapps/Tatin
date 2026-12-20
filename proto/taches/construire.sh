#!/bin/bash
# Construit le planificateur de tâches (taches/taches.c) dans la racine macOS.
set -e
cd "$(dirname "$0")"
D=../../apple-binaries/rootfs/Library/OpenMac
mkdir -p "$D"
../sdk/cc-mac -O1 -o "$D/taches" taches.c ../tests/stub/libSystem.tbd
# Spotlight refuse les messages de Mail tant que ce fichier témoin manque (corespotlightd, blocklistCheck)
T="../../apple-binaries/rootfs/Library/Application Support/Apple/Spotlight"
mkdir -p "$T"
[ -e "$T/MailUsesCoreSpotlight" ] || : >"$T/MailUsesCoreSpotlight"
echo "installé : $D/taches"
