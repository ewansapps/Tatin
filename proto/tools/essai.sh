#!/bin/bash
# Essai automatique d'une application : lance la session, attend, joue un
# scénario Python (fonctions de tools/evenements.py), attend la fin.
# Usage : [DUREE=50] [ATTENTE=25] essai.sh SCENARIO.py PROGRAMME [arguments]
cd "$(dirname "$0")/.." || exit 1
make -s -C loader 2>&1 | grep -E "error|erreur" && exit 1
sc=$(realpath "$1"); shift
export OPENMAC_ECRAN=${OPENMAC_ECRAN:-/tmp/openmac-ecran} OPENMAC_OSLOG=$(tools/oslog-addrs.sh) PYTHONPATH=$PWD/tools PYTHONDONTWRITEBYTECODE=1
s=$(mktemp); tools/session.sh -t "${DUREE:-50}" "$@" >"$s" 2>&1 &
until grep -qs "lancement de l'app" "$s" || ! kill -0 $! 2>/dev/null; do sleep 1; done
sleep "${ATTENTE:-25}"; python3 "$sc"; wait; tail -1 "$s"; rm -f "$s"
grep -HE 'message de plantage|timed out|\*\*\* (Ill|Seg|Bus)|s.arrête :' /tmp/openmac-session/*.log | cut -c1-250
