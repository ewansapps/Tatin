#!/bin/bash
# Trousseau « session » de macOS (mots de passe de Mail…) : créé la première fois, déverrouillé à chaque session, comme
# loginwindow le fait avec le mot de passe de l'utilisateur. Ici le mot de passe est tiré au hasard et gardé dans un
# fichier lisible par l'utilisateur seul. Lancé par session.sh (OPENMAC_LIER). Usage : trousseau.sh DOSSIER_MAISON
cd "$(dirname "$0")/../loader" || exit 1
umask 077
CLE=$(realpath ../../apple-binaries)/donnees/trousseau.cle
T=$1/Library/Keychains; mkdir -p "$T"
# commandes par l'entrée standard : en argument, le mot de passe serait visible de tous dans la liste des programmes
securite() { timeout 60 ./openmac -U -v "${VERBOSITE:-1}" -r ../../apple-binaries/rootfs /usr/bin/security -i; }
if [ ! -e "$T/login.keychain-db" ]; then
  [ -s "$CLE" ] || { head -c 24 /dev/urandom | base64 -w0 | tr '+/' '-_' >"$CLE.n" && mv "$CLE.n" "$CLE"; }
  printf '%s\n' "create-keychain -p $(<"$CLE") login.keychain" 'set-keychain-settings login.keychain' 'login-keychain -s login.keychain' | securite
fi
[ -s "$CLE" ] || { echo "trousseau : $CLE manque, mots de passe inaccessibles"; exit 1; }
printf '%s\n' "unlock-keychain -p $(<"$CLE") login.keychain" 'show-keychain-info login.keychain' | securite
