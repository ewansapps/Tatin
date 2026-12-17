#!/bin/bash
# Piles d'appels côté macOS de tous les threads d'un processus openmac vivant.
# Usage : piles.sh PID [nombre de cadres]
# gdb s'attache, remonte jusqu'au cadre interrompu par le signal (piège
# système), puis suit la chaîne des pointeurs de cadre ; sym.sh traduit.
d=$(dirname "$0")
pid=$1; n=${2:-12}
timeout "${PILES_DELAI:-60}" gdb -p "$pid" -batch -x "$d/piles.py" 2>/dev/null | grep '^THREAD' | while read -r _ tid addrs; do
    [ -z "$addrs" ] && continue
    echo "== thread $tid"
    "$d/sym.sh" $addrs 2>/dev/null | sed -E 's/.*\(__TEXT[^)]*\) //; s/^(0x[0-9a-f]+) +⨯.*/\1 ?/' | head -n "$n"
done
