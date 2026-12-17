#!/bin/sh
# Lance un démon de macOS dans openmac comme launchd le ferait, d'après son
# plist : programme et arguments (ProgramArguments), services Mach déclarés
# d'avance (MachServices -> OPENMAC_SERVICES), variables d'environnement
# (EnvironmentVariables), en root (-U) pour un démon (LaunchDaemons), sous
# l'utilisateur pour un agent (LaunchAgents). Les autres processus openmac trouvent
# ses services par le pont (loader/pont.c).
# Usage : tools/demon.sh com.apple.notifyd [options d'openmac, ex. -v 1]
cd "$(dirname "$0")/../loader" || exit 1
SYS=../../apple-binaries/system
label=$1; shift
plist="$SYS/System/Library/LaunchDaemons/$label.plist"
ROOT=-U
if [ ! -f "$plist" ]; then # agent par utilisateur : sans les droits root
  plist="$SYS/System/Library/LaunchAgents/$label.plist"
  ROOT=
fi
[ -f "$plist" ] || { echo "plist introuvable pour $label" >&2; exit 1; }
eval "$(python3 - "$plist" <<'PY'
import plistlib, shlex, sys
d = plistlib.load(open(sys.argv[1], 'rb'))
args = d.get('ProgramArguments') or [d['Program']]
print('OPENMAC_SERVICES=' + shlex.quote(','.join(d.get('MachServices', {}))))
env = dict(d.get('EnvironmentVariables', {}))
env.setdefault('XPC_SERVICE_NAME', d['Label'])  # comme launchd pour chaque job
print('ENVOPTS=' + shlex.quote(' '.join('-e ' + shlex.quote(k + '=' + v) for k, v in env.items())))
print('PROG=' + shlex.quote(' '.join(shlex.quote(a) for a in args)))
PY
)"
export OPENMAC_SERVICES
# ARGS_APP : arguments ajoutés au programme (langue…)
eval exec ./openmac $ROOT "$@" $ENVOPTS -r ../../apple-binaries/rootfs $PROG $ARGS_APP
