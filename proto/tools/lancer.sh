#!/bin/sh
# Lance une application macOS dans la session en cours (tools/session.sh).
# Usage : tools/lancer.sh TextEdit | /chemin/macOS/App.app | /chemin/macOS/programme [arguments...]
# Un nom simple est cherché dans les applications d'Apple, /Applications puis ~/Applications.
cd "$(dirname "$0")/../loader" || exit 1
. ../tools/langue.sh; langue_mac ../../apple-binaries/system # (dans une session : déjà fixée par session.sh)
B=$(realpath ../../apple-binaries)
app=$1; shift
case $app in
  /*) ;;
  *) for d in /System/Applications /System/Applications/Utilities /System/Library/CoreServices; do
       [ -d "$B/system$d/$app.app" ] && { app=$d/$app.app; break; }
     done
     case $app in /*) ;; *) [ -d "$B/rootfs/Applications/$app.app" ] && app=/Applications/$app.app || app=/Users/mac/Applications/$app.app ;; esac ;;
esac
case $app in
  *.app)
    paquet=$app
    case $app in /Users/mac/*) h=$B/donnees/maison${app#/Users/mac} ;; /Applications/*) h=$B/rootfs$app ;; *) h=$B/system$app ;; esac
    [ -f "$h/Contents/Info.plist" ] || { echo "application introuvable : $app" >&2; exit 1; }
    # application Mac Catalyst (Météo, Bourse…) : UIKitSystem ne lui crée de fenêtre que si runningboardd
    # l'a lancée comme une application ; passer par « open » sauf demande contraire (OUVRIR vide : le lanceur)
    [ -z "${OUVRIR+x}" ] && grep -q UIApplicationSceneManifest "$h/Contents/Info.plist" && OUVRIR=1
    app=$app/Contents/MacOS/$(python3 -I -c 'import plistlib,sys;print(plistlib.load(open(sys.argv[1],"rb"))["CFBundleExecutable"])' "$h/Contents/Info.plist") ;;
esac
linux=$(cat /tmp/openmac-session/linux 2>/dev/null) # le même que celui de la session (tools/session.sh)
export OPENMAC_MAISON=1 OPENMAC_LIER="${OPENMAC_LIER:-${OPENMAC_DOSSIER_MAISON:-$B/donnees/maison}:/Users/mac,$B/donnees/mds:/private/var/db/mds,$B/donnees/gpu/aircache:/Library/GPUBundles/nvmtl/aircache,$B/donnees/gpu/spvcache:/Library/GPUBundles/nvmtl/spvcache${linux:+,~$linux:/Users/mac/Linux}}" OPENMAC_DISKARB=1 OPENMAC_TRACE="$TRACE_APP"
unset OPENMAC_ECRAN
paquet=${paquet-}
# GPU=1 : l'application peut utiliser la vraie carte NVIDIA (Metal) ; GPU=2 : WindowServer aussi (session.sh)
[ "${GPU:-0}" != 0 ] && export OPENMAC_NVRM_LIMITE=-1
# OUVRIR=1 : par le « open » d'Apple, comme un clic dans le Dock (l'application y apparaît alors) ; arguments : des
# fichiers à ouvrir (chemins macOS)
[ -n "$OUVRIR" ] && [ -n "$paquet" ] && exec ./openmac ${APP_OPTS--U} -v "${VERBOSITE:-1}" -r ../../apple-binaries/rootfs /usr/bin/open -a "$paquet" "$@"
# NSAutoFillHeuristicsEnabled : sans l'assistant de Safari, AppKit relancerait
# sans fin le remplissage automatique dès qu'un champ de texte existe
# outil en ligne de commande (hors .app, ex. /usr/bin/afplay) : ses seuls arguments
[ -z "$paquet" ] && case $app in /usr/*|/bin/*|/sbin/*) exec ./openmac ${APP_OPTS--U} -v "${VERBOSITE:-1}" -r ../../apple-binaries/rootfs "$app" "$@" ;; esac
exec ./openmac ${APP_OPTS--U} -v "${VERBOSITE:-1}" -r ../../apple-binaries/rootfs "$app" "$@" -NSAutoFillHeuristicsEnabled NO -NSAutomaticInlinePredictionEnabled NO -NSNavLastRootDirectory /Users/mac/Documents ${LANGUE_OPTS--AppleLanguages $MAC_LANGUES -AppleLocale $MAC_LOCALE}
