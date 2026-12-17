#!/bin/bash
# Monte en LECTURE SEULE chaque volume APFS d'une partition macOS dans /mnt/macos/volN, pour installer.sh.
# apfs-fuse ne sait pas écrire : la partition macOS ne peut pas être modifiée par ce script.
#
# Usage (dans ton propre terminal) :  sudo bash scripts/mount-macos-ro.sh [/dev/partition]
# Démontage :                          sudo bash scripts/mount-macos-ro.sh --umount
# Sans partition indiquée : celle qui s'appelle « macOS », sinon la seule partition APFS de la machine.
set -u
BASE=/mnt/macos
[ "$(id -u)" -eq 0 ] || { echo "À lancer avec sudo." >&2; exit 1; }

if [ "${1:-}" = "--umount" ]; then
  for d in "$BASE"/vol*; do
    mountpoint -q "$d" && umount "$d" && echo "démonté : $d"
    rmdir "$d" 2>/dev/null
  done
  exit 0
fi

command -v apfs-fuse >/dev/null || { echo "apfs-fuse manque (Arch : paquet AUR apfs-fuse-git ; sinon https://github.com/sgan81/apfs-fuse)" >&2; exit 1; }
DEV=${1:-}
if [ -z "$DEV" ]; then
  # la numérotation des disques peut changer d'un démarrage à l'autre : on cherche par le contenu
  liste=$(lsblk -rnpo NAME,FSTYPE,PARTLABEL | awk '$2 == "apfs" {print $1, $3}')
  DEV=$(awk '$2 == "macOS" {print $1; exit}' <<<"$liste")
  [ -n "$DEV" ] || [ "$(grep -c . <<<"$liste")" != 1 ] || DEV=${liste%% *}
  [ -n "$DEV" ] || { echo "Partition macOS introuvable ou ambiguë. Indique-la : sudo bash $0 /dev/…" >&2; lsblk -o NAME,SIZE,FSTYPE,PARTLABEL >&2; exit 1; }
fi
[ -b "$DEV" ] || { echo "$DEV n'est pas une partition." >&2; exit 1; }
echo "Partition macOS : $DEV"

mkdir -p "$BASE"
for i in 0 1 2 3 4 5 6 7; do
  mp="$BASE/vol$i"
  mountpoint -q "$mp" && { echo "vol$i déjà monté"; continue; }
  mkdir -p "$mp"
  # allow_other : pour que ton utilisateur normal puisse lire
  if err=$(apfs-fuse -v "$i" -o ro,allow_other "$DEV" "$mp" 2>&1); then
    echo "vol$i monté : $(ls "$mp/root" 2>/dev/null | head -6 | tr '\n' ' ')"
  else
    echo "vol$i : pas monté ($(echo "$err" | tail -1))"
    rmdir "$mp"
  fi
done
