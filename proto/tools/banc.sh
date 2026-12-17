#!/bin/bash
# Banc d'essai : lance chaque application une fois, sans interaction sauf un
# clic sur le menu Pomme, et garde captures et journaux.
# Usage : tools/banc.sh DOSSIER_RESULTATS APPLICATION.app (chemin macOS)...
cd "$(dirname "$0")/.." || exit 1
R=$(realpath -m "$1"); shift; mkdir -p "$R"
cat >"$R/scenario.py" <<'P'
from evenements import *
cap('1'); time.sleep(17); cap('2'); clic(28, 14); time.sleep(3); cap('3')
P
for app in "$@"; do
  n=$(basename "$app" .app); d="$R/$n"; mkdir -p "$d"
  case $app in /Users/mac/*) h=../apple-binaries/donnees/maison/${app#/Users/mac/} ;; *) h=../apple-binaries/system$app ;; esac
  x=$(python3 -I -c 'import plistlib,sys;print(plistlib.load(open(sys.argv[1],"rb"))["CFBundleExecutable"])' "$h/Contents/Info.plist")
  SORTIE=$d DUREE=45 ATTENTE=15 SAUVEGARDE=2 tools/essai.sh "$R/scenario.py" "$app/Contents/MacOS/$x" >"$d/resume.txt" 2>&1
  cp /tmp/openmac-session/*.log "$d/"
  echo "$n : $(grep -ho 'application : code [0-9]*' "$d/resume.txt")"
done
