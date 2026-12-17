#!/bin/sh
# Lance le vrai WindowServer de macOS dans openmac, comme launchd le ferait :
# en root (-U), avec l'argument -daemon, et ses services Mach (MachServices
# de son plist launchd) déclarés d'avance. Options supplémentaires d'openmac
# (ex. -v 2) en arguments.
cd "$(dirname "$0")/../loader" || exit 1
SYS=../../apple-binaries/system
OPENMAC_SERVICES=$(python3 -c "import plistlib,sys; print(','.join(plistlib.load(open(sys.argv[1],'rb'))['MachServices']))" \
    "$SYS/System/Library/LaunchDaemons/com.apple.WindowServer.plist") || exit 1
export OPENMAC_SERVICES
exec ./openmac -U "$@" -r ../../apple-binaries/rootfs \
    /System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServer -daemon
