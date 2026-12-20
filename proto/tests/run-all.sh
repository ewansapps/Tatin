#!/bin/bash
# Batterie de non-régression : programmes de test et vrais outils Apple.
# Usage : tests/run-all.sh [nombre de répétitions des tests de concurrence]
ulimit -Sn 1024 # limite d'Ubuntu (CachyOS : un million) : le chargeur doit la relever lui-même
cd "$(dirname "$0")/../loader" || exit 1
R=../../apple-binaries/rootfs
N=${1:-5}
pass=0; fail=0
check() { # nom, motif attendu, commande...
  local name=$1 want=$2; shift 2
  local out; out=$(timeout 30 ./openmac -r $R "$@" 2>&1); local rc=$?
  if [ $rc -eq 0 ] && grep -q -- "$want" <<<"$out"; then pass=$((pass+1)); echo "OK    $name"
  else fail=$((fail+1)); echo "ÉCHEC $name (code $rc)"; tail -3 <<<"$out" | sed 's/^/      /'; fi
}
check hello        "Bonjour depuis macOS"    /opt/tests/hello
check echo         "salut"                   /bin/echo salut
check cat          "ProductBuildVersion"     /bin/cat /System/Library/CoreServices/SystemVersion.plist
check uname        "Darwin"                  /usr/bin/uname -a
check sw_vers      "$(sed -n "/>ProductVersion</{n;s/[^0-9]*\([0-9.]*\).*/\1/p}" ../../apple-binaries/system/System/Library/CoreServices/SystemVersion.plist)"                  /usr/bin/sw_vers
check date         "20"                      /bin/date
check env          "PATH="                   /usr/bin/env
check ls           "sw_vers"                 /bin/ls -la /usr/bin
check pwd          "/usr/bin"                -w /usr/bin /bin/pwd
check bootstrap    "bootstrap : ok"          /opt/tests/bootstrap
check xpcpipe      "tuyau XPC : ok"          /opt/tests/xpcpipe
check iokit        "iokit : ok"              /opt/tests/iokit
check gpuw         "gpuw : ok"               /opt/tests/gpuw
check surface      "surface : ok"            /opt/tests/surface
check surfaceplans "surfaceplans : ok"       /opt/tests/surfaceplans
check surfaceusage "surfaceusage : ok"       /opt/tests/surfaceusage
check surfacebulk  "surfacebulk : ok"        /opt/tests/surfacebulk
check minuteurmural "minuteurmural : ok"     /opt/tests/minuteurmural
check politiquefil "timeshare 1"             /opt/tests/politiquefil
check memoirelibre "host_statistics -> 0"    /opt/tests/memoirelibre
check eventlink    "eventlink : ok"          /opt/tests/eventlink
check trous        "trous : ok"             /opt/tests/trous
# pont Mach entre deux processus : serveur en arrière-plan, puis client
pont_out=$(mktemp)
timeout 20 ./openmac -r $R /opt/tests/pont serveur >"$pont_out" 2>&1 &
pont_pid=$!
sleep 0.5
check pont-client  "pont client : ok"        /opt/tests/pont client
wait $pont_pid
if grep -q "pont serveur : ok" "$pont_out"; then pass=$((pass+1)); echo "OK    pont-serveur"
else fail=$((fail+1)); echo "ÉCHEC pont-serveur"; tail -3 "$pont_out" | sed 's/^/      /'; fi
rm -f "$pont_out"
# AppKit a besoin des ressources du volume Système de macOS (superposé si monté).
if [ -d ../../apple-binaries/system/System/Library/Frameworks/AppKit.framework ] || ls -d /mnt/macos/vol*/root/System/Library/Frameworks/AppKit.framework >/dev/null 2>&1; then
  check appkit     "AppKit : ok"             /opt/tests/appkit
else
  echo "----- appkit ignoré : volume Système de macOS non monté (scripts/mount-macos-ro.sh)"
fi
check processus  "a-3-c3-143"              /bin/sh -c 'x=$(echo c b a | /usr/bin/awk "{print \$3}"); (exit 3); y=$?; z=$(/usr/bin/seq 3 | /usr/bin/tail -1); /bin/sh -c "kill -TERM \$\$"; echo "$x-$y-c$z-$?"'
check signaux    "recu fin"                /bin/zsh -f -c 'trap "x=recu" USR1; kill -USR1 $$; sleep 0.2 & wait; echo $x fin'
check jeton      "jeton : ok"              /opt/tests/jeton
check enumere    "Users/"                  /opt/tests/enumere /
check enumere-ref "id=[0-9]*\.[0-9]\{9,\}" /opt/tests/enumere /System/Library 0 ref
# GPU : pilote Metal NullMoth sur la carte NVIDIA de l'hôte.
if [ -e /dev/nvidiactl ] && [ -d $R/Library/GPUBundles/NVMTLDriver.bundle ]; then
  export OPENMAC_NVRM_LIMITE=-1
  check metal      "metal : ok"              /opt/tests/metal
  check metalfill  "metalfill : ok"          /opt/tests/metalfill
  unset OPENMAC_NVRM_LIMITE
else
  echo "----- metal ignoré : pas de carte NVIDIA ou pilote NullMoth absent"
fi
for i in $(seq 1 "$N"); do
  check "threads #$i"  "compteur = 400000"   /opt/tests/threads
  check "dispatch #$i" "sémaphore : ok"      /opt/tests/dispatch
  check "kqueue #$i"   "dispatch_after : ok" /opt/tests/kq
  check "réserve #$i"  "réserve : ok"       /opt/tests/reserve
  check "sources #$i"  "-> ok"               /opt/tests/sources
  check "machmsg #$i"  "IPC Mach : ok"       /opt/tests/machmsg
  check "mainq #$i"    "messages : ok"       /opt/tests/mainq
  check "cfrunloop #$i" "CFRunLoop : ok"     /opt/tests/cfrunloop
  check "psynch #$i"   "-> ok"               /opt/tests/psynch
  check "psynch2 #$i"  "psynch2 -> ok"       /opt/tests/psynch2
done
if bash ../tests/reseau.sh; then echo "OK    reseau"; pass=$((pass+1)); else echo "ECHEC reseau"; fail=$((fail+1)); fi
echo "--- $pass réussi(s), $fail échec(s)"
[ $fail -eq 0 ]
