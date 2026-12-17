#!/bin/bash
# Observe ce qu'un service XPC lit dans les réponses de launchd (clés demandées à libxpc).
cd "$(dirname "$0")/../loader"; C=../../apple-binaries/dyld-cache/dyld_shared_cache_x86_64h
[ -s /tmp/.xpc-addrs ] || for s in _xpc_dictionary_get_value _xpc_dictionary_get_string _xpc_dictionary_get_int64 _xpc_dictionary_get_uint64 _xpc_dictionary_get_bool _xpc_dictionary_get_dictionary _xpc_dictionary_get_array _xpc_dictionary_copy_mach_send __xpc_dictionary_extract_mach_recv _xpc_dictionary_get_data; do ipsw dyld symaddr $C $s --image libxpc.dylib 2>/dev/null | head -1 | cut -f1 | tr -d ':'; done | paste -sd, > /tmp/.xpc-addrs
H=${1:-/System/Library/Frameworks/ApplicationServices.framework/Versions/A/Frameworks/HIServices.framework/Versions/A/XPCServices/com.apple.hiservices-xpcservice.xpc/Contents/MacOS/com.apple.hiservices-xpcservice}
N=$(basename "$H")
OPENMAC_TRACE=$(cat /tmp/.xpc-addrs) OPENMAC_TRACE_STR=1 OPENMAC_OSLOG=$(../tools/oslog-addrs.sh) OPENMAC_SERVICES=$N timeout 8 ./openmac -U -v 1 -e XPC_SERVICE_NAME=$N -r ../../apple-binaries/rootfs "$H" 2>&1
