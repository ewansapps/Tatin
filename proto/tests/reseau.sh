#!/bin/bash
# Réseau, sans sortir de la machine : page servie en local, lue par le curl de macOS
# (IPv4, IPv6, gros fichier), nom de site par tools/resolveur.py, connexion refusée.
cd "$(dirname "$0")/../loader" || exit 1
T=$(mktemp -d); srv=; srv6=; res=
trap 'kill $srv $srv6 $res 2>/dev/null; rm -rf "$T"' EXIT
head -c 20000000 /dev/urandom > "$T/gros"; mkdir "$T/r"
python3 -I -u -m http.server 0 --bind 127.0.0.1 -d "$T" >"$T/j4" 2>/dev/null & srv=$!
python3 -I -u -m http.server 0 --bind ::1 -d "$T" >"$T/j6" 2>/dev/null & srv6=$!
python3 -I ../tools/resolveur.py 2>/dev/null & res=$! # sans effet si une session a déjà le sien
python3 -c "import time; time.sleep(1.5)"
p4=$(grep -oE 'port [0-9]+' "$T/j4" | cut -d' ' -f2); p6=$(grep -oE 'port [0-9]+' "$T/j6" | cut -d' ' -f2)
mac() { OPENMAC_LIER="$T/r:/private/tmp/r" timeout 40 ./openmac -U -r ../../apple-binaries/rootfs /usr/bin/curl -sS -m 20 -o /private/tmp/r/f "$@" 2>/dev/null; }
pareils() { python3 -I -c 'import filecmp, sys; sys.exit(not filecmp.cmp(*sys.argv[1:], shallow=False))' "$T/gros" "$T/r/f" 2>/dev/null; } # « cmp » n'est pas installé partout
ok=0
for u in "http://127.0.0.1:$p4/gros" "http://[::1]:$p6/gros" "http://localhost:$p4/gros"; do
  rm -f "$T/r/f"; mac "$u" && pareils || { echo "échec : $u"; ok=1; }
done
mac http://127.0.0.1:9/; [ $? = 7 ] || { echo "échec : connexion refusée"; ok=1; }
exit $ok
