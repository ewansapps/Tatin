#!/bin/bash
# Monte en LECTURE SEULE chaque volume APFS d'une partition macOS dans /mnt/macos/volN, pour installer.sh.
# apfs-fuse ne sait pas écrire : la partition macOS ne peut pas être modifiée par ce script.
#
# Usage (dans ton propre terminal) :  sudo bash scripts/mount-macos-ro.sh [/dev/partition]
# Démontage :                          sudo bash scripts/mount-macos-ro.sh --umount
# Sans partition indiquée : celle qui s'appelle « macOS », sinon la seule partition APFS de la machine.
set -u
. "$(dirname "$(realpath "$0")")/../proto/tools/langue.sh"
BASE=/mnt/macos
[ "$(id -u)" -eq 0 ] || { T "À lancer avec sudo." "Run this with sudo." >&2; exit 1; }

if [ "${1:-}" = "--umount" ]; then
  for d in "$BASE"/vol*; do
    mountpoint -q "$d" && umount "$d" && T "démonté : $d" "unmounted: $d"
    rmdir "$d" 2>/dev/null
  done
  exit 0
fi

command -v apfs-fuse >/dev/null || { T "apfs-fuse manque (Arch : paquet AUR apfs-fuse-git ; sinon https://github.com/sgan81/apfs-fuse)" "apfs-fuse is missing (Arch: AUR package apfs-fuse-git; otherwise https://github.com/sgan81/apfs-fuse)" >&2; exit 1; }
DEV=${1:-}
if [ -z "$DEV" ]; then
  # la numérotation des disques peut changer d'un démarrage à l'autre : on cherche par le contenu
  liste=$(lsblk -rnpo NAME,FSTYPE,PARTLABEL | awk '$2 == "apfs" {print $1, $3}')
  DEV=$(awk '$2 == "macOS" {print $1; exit}' <<<"$liste")
  [ -n "$DEV" ] || [ "$(grep -c . <<<"$liste")" != 1 ] || DEV=${liste%% *}
  [ -n "$DEV" ] || { T "Partition macOS introuvable ou ambiguë. Indique-la : sudo bash $0 /dev/…" "macOS partition not found or ambiguous. Give it: sudo bash $0 /dev/…" >&2; lsblk -o NAME,SIZE,FSTYPE,PARTLABEL >&2; exit 1; }
fi
[ -b "$DEV" ] || { T "$DEV n'est pas une partition." "$DEV is not a partition." >&2; exit 1; }
T "Partition macOS : $DEV" "macOS partition: $DEV"

mkdir -p "$BASE"
for i in 0 1 2 3 4 5 6 7; do
  mp="$BASE/vol$i"
  mountpoint -q "$mp" && { T "vol$i déjà monté" "vol$i already mounted"; continue; }
  mkdir -p "$mp"
  # allow_other : pour que ton utilisateur normal puisse lire
  if err=$(apfs-fuse -v "$i" -o ro,allow_other "$DEV" "$mp" 2>&1); then
    contenu=$(ls "$mp/root" 2>/dev/null | head -6 | tr '\n' ' ')
    T "vol$i monté : $contenu" "vol$i mounted: $contenu"
  else
    err=$(tail -1 <<<"$err"); T "vol$i : pas monté ($err)" "vol$i: not mounted ($err)"
    rmdir "$mp"
  fi
done
