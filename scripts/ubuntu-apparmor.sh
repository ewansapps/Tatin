#!/bin/bash
# Ubuntu (23.10 et après) interdit aux programmes ordinaires de créer des « espaces de noms utilisateur », que le chargeur de
# Tatin utilise pour présenter à macOS ses propres dossiers. Ce script l'autorise pour ce seul programme, avec un profil
# AppArmor comme ceux d'Ubuntu pour Chrome : la protection reste active pour tout le reste, et le réglage survit au redémarrage.
#
# Usage (dans ton propre terminal) :  sudo bash scripts/ubuntu-apparmor.sh
# Retirer l'autorisation :             sudo bash scripts/ubuntu-apparmor.sh --retirer   (ou --remove)
# À relancer si le dossier de Tatin est déplacé. --bloque : code 0 si l'autorisation est nécessaire et manque (sans sudo).
set -u
ICI=$(dirname "$(dirname "$(realpath "$0")")"); PROG=$ICI/proto/loader/openmac; PROFIL=/etc/apparmor.d/tatin
. "$ICI/proto/tools/langue.sh"
# dans un profil, ces caractères ont un sens : les protéger
MOTIF=$(sed 's/[][\\*?{}^"]/\\&/g' <<<"$PROG")
LIGNE="profile tatin \"$MOTIF\" flags=(unconfined) {"

if [ "${1:-}" = --bloque ]; then
  [ "$(cat /proc/sys/kernel/apparmor_restrict_unprivileged_userns 2>/dev/null)" = 1 ] && ! grep -qsxF "$LIGNE" "$PROFIL"
  exit
fi
[ "$(id -u)" -eq 0 ] || { T "À lancer avec sudo." "Run this with sudo." >&2; exit 1; }
if [ "${1:-}" = --retirer ] || [ "${1:-}" = --remove ]; then
  [ -f "$PROFIL" ] || { T "Aucune autorisation à retirer." "No permission to remove."; exit 0; }
  apparmor_parser -R "$PROFIL"; rm -f "$PROFIL" && T "Autorisation retirée." "Permission removed."
  exit
fi
command -v apparmor_parser >/dev/null && [ -e /proc/sys/kernel/apparmor_restrict_unprivileged_userns ] || { T "Ce système n'a pas cette restriction : rien à faire." "This system doesn't have this restriction: nothing to do."; exit 0; }
[ -f "$ICI/proto/loader/main.c" ] || { T "Ce script doit rester dans le dossier de Tatin." "This script must stay in the Tatin folder." >&2; exit 1; }

NOUVEAU=$(mktemp) || exit 1
trap 'rm -f "$NOUVEAU"' EXIT
cat >"$NOUVEAU" <<PROFIL_FIN
# Tatin (https://github.com/ewansapps/Tatin), written by scripts/ubuntu-apparmor.sh
# Allows everything, like a program without a profile, plus unprivileged user namespaces.
abi <abi/4.0>,
include <tunables/global>

$LIGNE
  userns,

  include if exists <local/tatin>
}
PROFIL_FIN
# vérifié et chargé d'abord : un profil refusé n'est jamais installé
apparmor_parser -r "$NOUVEAU" || { T "AppArmor a refusé le profil : rien n'a été installé." "AppArmor rejected the profile: nothing was installed." >&2; exit 1; }
install -m 644 -o root -g root "$NOUVEAU" "$PROFIL" || exit 1
T "Tatin est autorisé, y compris après un redémarrage : $PROFIL" "Tatin is now allowed, including after a reboot: $PROFIL"
