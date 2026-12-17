#!/bin/sh
# Nomme les routines MIG envoyées dans une trace openmac (-v 2 avec
# OPENMAC_PILE_ENVOI=1) : le premier appelant de mach_msg est la fonction
# cliente générée par MIG, dont le nom est un symbole du cache dyld.
# Usage : mig-names.sh TRACE [MOTIF_ID]   (ex. MOTIF_ID='0x(a|b)[0-9a-f]{2}')
log=$1; pat=${2:-'0x[0-9a-f]+'}
grep -A1 -E "envoi id $pat " "$log" | awk '
  /envoi id/ { match($0, /envoi id 0x[0-9a-f]+/); id = substr($0, RSTART + 9, RLENGTH - 9) }
  /envoi : pile/ { n = split($0, f, " "); k = 0; for (i = 1; i <= n; i++) if (f[i] ~ /^0x7ff8/) { k++; if (k == 2) { print id, f[i]; break } } }' |
sort -u | while read -r id addr; do
  printf "%d %s " "$id" "$id"
  "$(dirname "$0")/sym.sh" "$addr" 2>/dev/null | grep -oE '_[A-Za-z0-9_]+ \+' | head -1 | sed 's/ +//'
done | sort -n -u
