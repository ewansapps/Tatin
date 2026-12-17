#!/bin/bash
# Traduit des adresses du dyld shared cache en « image : symbole ».
# Usage : sym.sh ADRESSE...
A=$(realpath "$(dirname "$0")/../../apple-binaries")
DSC=$A/dyld-cache/dyld_shared_cache_x86_64h; [ -f "$DSC" ] || DSC=$A/mnt/root/System/Library/dyld/dyld_shared_cache_x86_64h
for a in "$@"; do
  printf '%s  ' "$a"
  ipsw dyld a2s "$DSC" "$a" -d -i --cache "$A/dsc.a2s" --no-color 2>&1 \
    | grep -vE 'Loading|Parsing|Creating|addr to sym' | tr '\n' ' ' | sed 's/  */ /g'
  echo
done
