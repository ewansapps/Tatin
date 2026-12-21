#!/bin/bash
# Construit le service de notifications (service.m) dans la racine macOS ; tools/notifications.py le lance.
set -e
cd "$(dirname "$0")"
D=../../apple-binaries/rootfs/Library/OpenMac
mkdir -p "$D"
../sdk/cc-mac -O1 -fobjc-arc -o "$D/notifications.n" service.m ../tests/stub/{libSystem,libobjc,CoreFoundation,CoreServices,Foundation,UserNotifications}.tbd
mv "$D/notifications.n" "$D/notifications"
echo "installé : $D/notifications"
