#!/bin/sh
# Adresses des fonctions os_log de libsystem_trace dans le cache dyld (pour
# OPENMAC_OSLOG : messages os_log affichés par le chargeur). Résultat mis en
# cache dans le dossier du cache dyld.
C=$(dirname "$0")/../../apple-binaries/dyld-cache
F=$C/.oslog-addrs
if [ ! -s "$F" ]; then
  for s in __os_log_impl __os_log_error_impl __os_log_debug_impl __os_log_fault_impl; do
    ipsw dyld symaddr "$C/dyld_shared_cache_x86_64h" $s --image libsystem_trace.dylib 2>/dev/null | head -1 | cut -f1 | tr -d ':'
  done | paste -sd, > "$F"
fi
cat "$F"
