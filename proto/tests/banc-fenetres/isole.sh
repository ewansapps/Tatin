#!/bin/bash
# Lance un script d'essai avec sa propre session macOS, sans toucher à celle de l'utilisateur : /tmp, processus et réseau
# séparés, écritures dans apple-binaries jetées à la fin. Usage : isole.sh socket-wayland script.sh   (GPU=0 conseillé)
R=$XDG_RUNTIME_DIR; B=$(realpath "$(dirname "$0")/../../../apple-binaries"); s=$(realpath "$2")
exec bwrap --dev-bind / / --tmpfs /tmp --bind "$(dirname "$s")" "$(dirname "$s")" --tmpfs /dev/shm --proc /proc --unshare-pid --unshare-net --unshare-ipc --die-with-parent \
  --overlay-src "$B" --tmp-overlay "$B" --tmpfs "$R" --bind "$R/$1" "$R/$1" --bind "$R/hypr" "$R/hypr" --setenv WAYLAND_DISPLAY "$1" bash "$s"
