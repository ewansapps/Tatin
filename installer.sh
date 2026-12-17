#!/bin/bash
# Installe openmac : récupère les fichiers de macOS (téléchargés chez Apple avec --telecharger, ou copiés d'un macOS déjà
# installé), compile le projet, le teste, puis met le Launcher dans le menu. Aucun droit administrateur n'est demandé.
#
# Usage : ./installer.sh [options]
#   --verifier            vérifie seulement que cette machine convient (aucune écriture)
#   --telecharger         télécharge macOS 26.7.2 depuis les serveurs d'Apple (10 Go) : aucune partition macOS nécessaire
#   --systeme DOSSIER     volume « Système » de macOS (sinon cherché dans /mnt/macos, voir scripts/mount-macos-ro.sh)
#   --preboot DOSSIER     volume « Preboot » de macOS
#   --donnees DOSSIER     volume « Données » (facultatif : pilote NVIDIA déjà installé sous macOS)
#   --cryptex IMAGE       image os.dmg du cryptex (au lieu de --preboot)
#   --pilote-gpu SOURCE   pilote Metal NullMoth : archive nullmoth-nvidia-X.tar.gz ou dossier décompressé (facultatif)
#   --refaire             recopie macOS même s'il l'a déjà été (tes documents macOS sont gardés)
#   --sans-tests          ne lance pas les tests
#   --sans-menu           n'ajoute pas le Launcher au menu d'applications
#
# Le script peut être relancé : ce qui est déjà fait n'est pas refait, une copie interrompue reprend où elle en était.
set -uo pipefail
ICI=$(dirname "$(realpath "$0")"); B=$ICI/apple-binaries; P=$ICI/proto
[ -f "$P/loader/main.c" ] || { echo "installer.sh doit rester à la racine du projet." >&2; exit 1; }
VERSION_TESTEE="26.7.2 (25G332)"
verifier= systeme= preboot= donnees= cryptex= pilote= refaire= telecharger= tests=1 menu=1

if [ -t 1 ]; then g=$'\e[1m' v=$'\e[32m' j=$'\e[33m' r=$'\e[31m' n=$'\e[0m'; else g= v= j= r= n=; fi
etape() { echo; echo "$g== $*$n"; }
ok() { echo "  $v✓$n $*"; }
avis() { echo "  $j!$n $*"; }
rate() { echo "  $r✗$n $*"; }
arret() { echo; echo "$r$*$n" >&2; exit 1; }

while [ $# -gt 0 ]; do
  case $1 in
    --verifier) verifier=1 ;;
    --refaire) refaire=1 ;;
    --telecharger) telecharger=1 ;;
    --sans-tests) tests= ;;
    --sans-menu) menu= ;;
    --systeme|--preboot|--donnees|--cryptex|--pilote-gpu)
      [ $# -ge 2 ] && [ -e "$2" ] || arret "$1 : fichier ou dossier introuvable (${2:-rien})"
      c=$(realpath "$2")
      case $1 in --systeme) systeme=$c ;; --preboot) preboot=$c ;; --donnees) donnees=$c ;; --cryptex) cryptex=$c ;; *) pilote=$c ;; esac
      shift ;;
    -h|--help|--aide) sed -n '2,/^set /{/^set /d;s/^# \{0,1\}//p}' "$0"; exit 0 ;;
    *) arret "option inconnue : $1 (voir ./installer.sh --aide)" ;;
  esac
  shift
done
[ -z "$telecharger" ] || [ -z "$systeme$preboot$cryptex" ] || arret "--telecharger ne va pas avec --systeme, --preboot ou --cryptex."
[ "$(id -u)" != 0 ] || arret "À lancer avec ton compte habituel, sans sudo."

# ---------------------------------------------------------------- état actuel
a_systeme() { [ -d "$B/system/System/Library/Frameworks/AppKit.framework" ]; }
a_cache() { [ -s "$B/dyld-cache/dyld_shared_cache_x86_64h" ] && [ -d "$B/cryptex/System" ]; }
a_etc() { grep -qs '^mac:' "$B/system-data/private/etc/passwd"; }
a_pilote() { [ -d "$B/rootfs/Library/GPUBundles/NVMTLDriver.bundle" ]; }
importer=; { a_systeme && a_cache && a_etc && [ -z "$refaire" ]; } || importer=1

# ---------------------------------------------------------------- vérifications
etape "Vérification de la machine"
grave=0
[ "$(uname -m)" = x86_64 ] && ok "processeur x86_64" || { rate "il faut un processeur x86_64 (Intel ou AMD)"; grave=1; }
manque=; for d in avx2 bmi1 bmi2 fma movbe; do grep -qwm1 "$d" /proc/cpuinfo || manque="$manque $d"; done
[ -z "$manque" ] && ok "instructions AVX2, BMI, FMA" || { rate "instructions absentes du processeur :$manque (il faut au moins Haswell ou Zen)"; grave=1; }
IFS=.- read -r maj min _ < <(uname -r)
if [ "$maj" -gt 5 ] || { [ "$maj" = 5 ] && [ "$min" -ge 11 ]; }; then ok "noyau Linux $maj.$min"; else rate "noyau Linux $maj.$min : il faut au moins 5.11"; grave=1; fi
if unshare -Urm true 2>/dev/null; then ok "espaces de noms utilisateur"
else
  rate "espaces de noms utilisateur refusés. Sur Ubuntu : sudo sysctl kernel.apparmor_restrict_unprivileged_userns=0"; grave=1
fi
[ -n "${WAYLAND_DISPLAY:-}" ] && ok "session Wayland" || avis "pas de session Wayland ici : le mode fenêtres en a besoin"

# outil vérifié | paquet Arch | Debian, Ubuntu | Fedora | [rôle, si facultatif]
DEPS='
cmd:gcc|gcc|build-essential|gcc
cmd:make|make|make|make
cmd:clang|clang|clang|clang
cmd:ld.lld|lld|lld|lld
lib:wayland-client|wayland|libwayland-dev|wayland-devel
cmd:wayland-scanner|wayland|libwayland-bin|wayland-devel
lib:wayland-protocols|wayland-protocols|wayland-protocols|wayland-protocols-devel
cmd:pkg-config|pkgconf|pkg-config|pkgconf-pkg-config
cmd:python3|python|python3|python3
py:PIL|python-pillow|python3-pil|python3-pillow
gtk:|python-gobject gtk4 libadwaita|python3-gi gir1.2-gtk-4.0 gir1.2-adw-1|python3-gobject gtk4 libadwaita
cmd:rsync|rsync|rsync|rsync
cmd:rsvg-convert|librsvg|librsvg2-bin|librsvg2-tools
cmd:bsdtar|libarchive|libarchive-tools|bsdtar
cmd:7z|7zip|7zip|7zip
cmd:ss|iproute2|iproute2|iproute
cmd:pgrep|procps-ng|procps|procps-ng
cmd:file|file|file|file
cmd:curl|curl|curl|curl
cmd:flock|util-linux|util-linux|util-linux-core
cmd:update-desktop-database|desktop-file-utils|desktop-file-utils|desktop-file-utils
static:|glibc|libc6-dev|glibc-static
lib:libpipewire-0.3|libpipewire|libpipewire-0.3-dev|pipewire-devel|son
cmd:notify-send|libnotify|libnotify-bin|libnotify|notifications
lib:sdl3|sdl3|libsdl3-dev|SDL3-devel|bureau macOS complet dans une fenêtre
'
present() {
  case $1 in
    cmd:*) command -v "${1#cmd:}" >/dev/null ;;
    lib:*) pkg-config --exists "${1#lib:}" 2>/dev/null ;;
    py:*) python3 -I -c "import ${1#py:}" 2>/dev/null ;;
    gtk:) python3 -I -c 'import gi; gi.require_version("Gtk", "4.0"); gi.require_version("Adw", "1"); gi.require_version("GioUnix", "2.0")' 2>/dev/null ;;
    static:) echo 'int main(void){return 0;}' | gcc -static -x c - -o /dev/null 2>/dev/null ;;
  esac
}
if command -v pacman >/dev/null; then col=2 inst="sudo pacman -S --needed"
elif command -v apt-get >/dev/null; then col=3 inst="sudo apt install"
elif command -v dnf >/dev/null; then col=4 inst="sudo dnf install"
else col=2 inst="Paquets à installer (noms d’Arch Linux) :"; fi
paquets= options=
while IFS='|' read -r quoi arch deb fed role; do
  [ -n "$quoi" ] || continue
  present "$quoi" && continue
  nom=$(printf '%s|%s|%s|%s' "$quoi" "$arch" "$deb" "$fed" | cut -d'|' -f$col)
  if [ -n "$role" ]; then options="$options $nom"; avis "facultatif, absent : $nom ($role)"; else paquets="$paquets $nom"; fi
done <<<"$DEPS"
if [ -n "$paquets" ]; then rate "programmes manquants. À lancer dans ton terminal :"; echo "      $inst $(tr ' ' '\n' <<<"$paquets" | grep . | sort -u | tr '\n' ' ')"; grave=1
else ok "programmes et bibliothèques nécessaires"; fi
[ -z "$options" ] || echo "      $inst$options"

if [ -e /dev/nvidiactl ]; then ok "carte NVIDIA (pilote de NVIDIA) : accélération possible avec --pilote-gpu"
else avis "pas de carte NVIDIA avec son pilote : macOS sera dessiné par le processeur (plus lent, sans Metal)"; fi

# ---------------------------------------------------------------- où est macOS ?
lire_version() { python3 -I -c 'import plistlib, sys; d = plistlib.load(open(sys.argv[1], "rb")); print(d["ProductVersion"], "(" + d["ProductBuildVersion"] + ")")' "$1/System/Library/CoreServices/SystemVersion.plist" 2>/dev/null; }
place() { # vérifie qu'il y a 30 Go, en comptant ce qui est déjà copié
  local libre deja=0; libre=$(($(df -Pk "$ICI" | awk 'NR==2 {print $4}') / 1048576))
  if [ -z "$refaire" ]; then [ -d "$B" ] && deja=$(du -sm "$B" 2>/dev/null | awk '{print int($1/1024)}')
  elif [ -d "$D" ]; then deja=$(du -sm "$D" | awk '{print int($1/1024)}'); fi
  if [ $((libre + deja)) -ge 30 ]; then ok "$libre Go libres"; else rate "$libre Go libres : il en faut 30"; grave=1; fi
}
D=$B/telechargement
if [ -n "$importer" ] && [ -n "$telecharger" ]; then
  etape "macOS $VERSION_TESTEE, depuis les serveurs d'Apple"
  python3 -I -c 'import sys, lzma, ssl, zlib; sys.exit(sys.version_info < (3, 9))' 2>/dev/null && ok "Python 3.9 ou plus récent" || { rate "il faut Python 3.9 ou plus récent, avec lzma et ssl"; grave=1; }
  message=$(python3 -I "$ICI/scripts/telecharger-macos.py" --disponible 2>&1) && ok "installateur disponible chez Apple" || { rate "installateur inaccessible chez Apple : $(tail -1 <<<"$message")"; grave=1; }
  place
elif [ -n "$importer" ]; then
  etape "Recherche de macOS"
  for d in /mnt/macos/*/root /mnt/macos/*; do
    [ -d "$d" ] || continue
    [ -z "$systeme" ] && [ -d "$d/System/Library/Frameworks/AppKit.framework" ] && [ -f "$d/usr/lib/dyld" ] && systeme=$d
    [ -z "$preboot" ] && compgen -G "$d/*/cryptex1/current/os.dmg" >/dev/null && preboot=$d
    [ -z "$donnees" ] && [ -f "$d/private/etc/passwd" ] && [ -d "$d/Library" ] && [ ! -d "$d/System/Library/Frameworks/AppKit.framework" ] && donnees=$d
  done
  if [ -z "$cryptex" ] && [ -n "$preboot" ]; then
    images=("$preboot"/*/cryptex1/current/os.dmg)
    [ -f "${images[0]}" ] && cryptex=${images[0]}
    [ ${#images[@]} -gt 1 ] && avis "plusieurs macOS dans Preboot : ${images[0]} est utilisé (--cryptex pour en choisir un autre)"
  fi
  if [ -n "$systeme" ] && [ -d "$systeme/System/Library/Frameworks/AppKit.framework" ]; then
    version=$(lire_version "$systeme"); ok "Système : $systeme, macOS ${version:-inconnu}"
    [ "$version" = "$VERSION_TESTEE" ] || avis "seul macOS $VERSION_TESTEE a été essayé : avec une autre version, attends-toi à des pannes"
  else
    rate "volume Système de macOS introuvable"; grave=1
    echo "      Télécharge-le chez Apple (10 Go) :  ./installer.sh --telecharger"
    echo "      ou monte ta partition macOS en lecture seule :  sudo bash scripts/mount-macos-ro.sh"
    echo "      ou indique les dossiers avec --systeme et --preboot."
  fi
  if [ -f "$cryptex" ]; then ok "Cryptex : $cryptex"; else rate "cryptex os.dmg introuvable (--preboot ou --cryptex)"; grave=1; fi
  [ -n "$donnees" ] && ok "Données : $donnees"
  command -v apfs-fuse >/dev/null && ok "apfs-fuse" || { rate "apfs-fuse manque (Arch : paquet AUR apfs-fuse-git ; sinon https://github.com/sgan81/apfs-fuse)"; grave=1; }
  place
else
  etape "macOS"; ok "déjà copié : macOS $(lire_version "$B/system") (--refaire pour recommencer)"
fi
[ $grave = 0 ] || arret "Installation impossible pour l'instant : corrige les points marqués ✗, puis relance le script."
[ -z "$verifier" ] || { echo; echo "Cette machine convient."; exit 0; }
ouvert() { local p; for p in $(pgrep -u "$(id -u)" -f '^\./openmac '); do case $(readlink "/proc/$p/cwd") in "$P"/*) return 0 ;; esac; done; return 1; }
if [ -n "$importer" ] && ouvert; then
  arret "macOS est ouvert : ferme-le d'abord (Launcher, ou proto/tools/app.sh --arret)."
fi

# ---------------------------------------------------------------- copie de macOS
mkdir -p "$B" && chmod 700 "$B"
T=$(mktemp -d) || exit 1
demonter() { fusermount3 -u "$T/image" 2>/dev/null || fusermount -u "$T/image" 2>/dev/null; }
fin() { mountpoint -q "$T/image" 2>/dev/null && demonter; mountpoint -q "$T/image" 2>/dev/null || rm -rf --one-file-system -- "${T:?}"; }
trap fin EXIT; trap 'exit 130' INT TERM HUP
# les seules suppressions : une ancienne copie et le dossier de téléchargement, dans apple-binaries (jamais « donnees », qui contient tes documents)
supprimer_ancien() { [ -e "${B:?}/${1:?}.ancien" ] || return 0; chmod -R u+w "${B:?}/${1:?}.ancien"; rm -rf --one-file-system -- "${B:?}/${1:?}.ancien"; }
poser() { # dossier « nom.partiel » (ou $2) terminé -> « nom », d'un coup
  supprimer_ancien "$1"
  if [ -e "$B/$1" ]; then mv "$B/$1" "$B/$1.ancien" || return 1; fi
  mv "${2:-$B/$1.partiel}" "$B/$1" && supprimer_ancien "$1"
}

copier() { # rsync avec progression ; quelques fichiers illisibles (droits) ne bloquent pas : les essentiels sont vérifiés ensuite
  local c; rsync -a --info=progress2 --no-inc-recursive --no-owner --no-group "$@" 2>"$T/erreurs"; c=$?; [ -t 1 ] || echo
  if [ $c = 23 ] || [ $c = 24 ]; then avis "$(grep -c '^rsync: ' "$T/erreurs") fichier(s) illisible(s) laissé(s) de côté :"; grep -m5 '^rsync: ' "$T/erreurs" | sed 's/^/      /'; return 0; fi
  [ $c = 0 ] || { tail -3 "$T/erreurs" >&2; arret "Copie interrompue. Relance le script : elle reprendra."; }
}

if [ -n "$importer" ] && [ -n "$telecharger" ]; then
  etape "Téléchargement de macOS dans apple-binaries (20 Go une fois extrait, à ne jamais publier)"
  parties=
  { [ -n "$refaire" ] || ! a_cache; } && parties="cryptex"
  { [ -n "$refaire" ] || ! a_systeme || { ! a_etc && [ ! -f "$D/modele/System/Library/Templates/Data/private/etc/passwd" ]; }; } && parties="$parties systeme"
  # shellcheck disable=SC2086 # une ou deux parties
  [ -z "$parties" ] || python3 -I "$ICI/scripts/telecharger-macos.py" "$D" $parties || arret "macOS n'est pas complet."
  case $parties in *cryptex*)
    poser dyld-cache "$D/dyld-cache" && poser cryptex "$D/cryptex" || arret "Impossible de mettre en place les bibliothèques" ;;
  esac
  case $parties in *systeme*)
    poser system "$D/systeme" || arret "Impossible de mettre en place apple-binaries/system" ;;
  esac
  systeme=$D/modele; ok "macOS $(lire_version "$B/system")"
elif [ -n "$importer" ]; then
  etape "Copie de macOS dans apple-binaries (20 Go, à ne jamais publier)"
  if [ -n "$refaire" ] || ! a_systeme; then
    echo "  volume Système : 15 Go, plusieurs minutes…"
    mkdir -p "$B/system.partiel"
    copier \
      --include='/System/Library/Extensions/' --include='/System/Library/Extensions/IOHIDFamily.kext/***' --exclude='/System/Library/Extensions/*' \
      --exclude=/System/Library/{KernelCollections,Kernels,Templates,'Desktop Pictures',LinguisticData,Perl} \
      --exclude=/{Users,Volumes,private,cores,dev} "$systeme/" "$B/system.partiel/"
    for f in usr/lib/dyld bin/zsh System/Library/Frameworks/AppKit.framework System/Library/LaunchDaemons/com.apple.WindowServer.plist System/Library/Extensions/IOHIDFamily.kext; do
      [ -r "$B/system.partiel/$f" ] || arret "Copie incomplète : $f manque."
    done
    poser system || arret "Impossible de mettre en place apple-binaries/system"; ok "volume Système"
  fi
  if [ -n "$refaire" ] || ! a_cache; then
    echo "  bibliothèques d'Apple : 6 Go…"
    # copie locale d'abord : lire une image APFS à travers un premier apfs-fuse est très lent
    mkdir -p "$B/dyld-cache.partiel" "$B/cryptex.partiel" "$T/image"
    copier --partial "$cryptex" "$B/os.dmg.partiel"
    apfs-fuse "$B/os.dmg.partiel" "$T/image" >/dev/null 2>"$T/erreur" || arret "Image du cryptex illisible : $(tail -1 "$T/erreur")"
    i=0; until [ -d "$T/image/root/System" ] || [ $i -gt 50 ]; do sleep 0.1; i=$((i+1)); done
    [ -f "$T/image/root/System/Library/dyld/dyld_shared_cache_x86_64h" ] || arret "Ce macOS ne contient pas les bibliothèques x86_64h : il faut un macOS pour processeur Intel."
    copier --include='dyld_shared_cache_x86_64h*' --exclude='*' "$T/image/root/System/Library/dyld/" "$B/dyld-cache.partiel/"
    copier --exclude='dyld_shared_cache*' "$T/image/root/" "$B/cryptex.partiel/"
    for f in "$T"/image/root/System/Library/dyld/dyld_shared_cache_x86_64h*; do
      [ "$(stat -c %s "$f")" = "$(stat -c %s "$B/dyld-cache.partiel/${f##*/}" 2>/dev/null)" ] || arret "Copie incomplète : ${f##*/}."
    done
    mkdir -p "$B/cryptex.partiel/System/Library/dyld"
    demonter
    poser dyld-cache && poser cryptex || arret "Impossible de mettre en place les bibliothèques"
    rm -f -- "${B:?}/os.dmg.partiel"; ok "bibliothèques d'Apple"
  fi
fi
if [ -n "$importer" ]; then
  if [ -n "$refaire" ] || ! a_etc; then
    # /private/etc : le modèle neuf d'Apple (rien de personnel), sinon celui du volume Données
    e=$systeme/System/Library/Templates/Data/private/etc
    [ -f "$e/passwd" ] || e=$donnees/private/etc
    [ -f "$e/passwd" ] || arret "Dossier /private/etc de macOS introuvable (--donnees)."
    mkdir -p "$B/system-data.partiel/private/etc"
    rsync -a --no-owner --no-group --chmod=u+rw --exclude='krb5.keytab' --exclude='ssh_host_*' --exclude='sudoers*' "$e/" "$B/system-data.partiel/private/etc/" || arret "Copie de /private/etc impossible."
    # compte « mac » : même numéro que le tien, pour que les fichiers t'appartiennent
    python3 -I - "$B/system-data.partiel/private/etc" "$(id -u)" <<'PY' || arret "Création du compte « mac » impossible."
import sys
etc, uid = sys.argv[1:]
for nom, milieu in (('passwd', ''), ('master.passwd', ':0:0:')):
    f, lignes = f'{etc}/{nom}', []
    try: texte = open(f, encoding='utf-8').read()
    except FileNotFoundError: continue
    for l in texte.splitlines():
        if l.startswith('mac:'): continue
        if l.startswith('root:'): l = l.replace(':/var/root:', ':/Users/mac:')
        lignes.append(l)
    lignes.append(f'mac:*:{uid}:20:{milieu}Utilisateur:/Users/mac:/bin/zsh')
    open(f, 'w', encoding='utf-8').write('\n'.join(lignes) + '\n')
PY
    fuseau=$(realpath /etc/localtime 2>/dev/null | sed -n 's|.*/zoneinfo/\(posix/\)\{0,1\}||p')
    ln -sfn "/var/db/timezone/zoneinfo/${fuseau:-UTC}" "$B/system-data.partiel/private/etc/localtime"
    poser system-data || arret "Impossible de mettre en place apple-binaries/system-data"; ok "réglages de base et compte « mac »"
  fi
  [ ! -d "$D" ] || { chmod -R u+w "${D:?}"; rm -rf --one-file-system -- "${D:?}"; }
fi

# racine de macOS : nos programmes et les applications ajoutées ; le reste vient de apple-binaries/system, superposé
R=$B/rootfs
mkdir -p "$R"/{Applications,Library/GPUBundles,Users,bin,dev,proc,opt/{tests,openmac},private/{etc,tmp,var/{tmp,db}},System/{Cryptexes/OS,Library,Volumes/Preboot/Cryptexes},usr/{bin,lib}} \
  "$B"/donnees/{maison/Applications,preferences/Audio,gpu/{aircache,spvcache},fond,lsd,mds,TCC,plantages}
[ -L "$R/tmp" ] || ln -s private/tmp "$R/tmp"
[ -L "$R/var" ] || ln -s private/var "$R/var"
[ -L "$R/System/Library/dyld" ] || ln -s /System/Cryptexes/OS/System/Library/dyld "$R/System/Library/dyld"
[ -L "$R/System/Volumes/Preboot/Cryptexes/OS" ] || ln -s /System/Cryptexes/OS "$R/System/Volumes/Preboot/Cryptexes/OS"

# ---------------------------------------------------------------- compilation
etape "Compilation"
construire() { if "${@:2}" >"$T/journal" 2>&1; then ok "$1"; else rate "$1"; tail -15 "$T/journal" | sed 's/^/      /'; arret "La compilation a échoué."; fi; }
construire "chargeur openmac (noyau XNU émulé)" make -C "$P/loader" -j"$(nproc)"
construire "mode fenêtres (Wayland)" "$P/fenetres/construire.sh"
construire "pilote audio" "$P/son/construire.sh"
construire "service de noms (Internet)" "$P/reseau/construire.sh"
construire "Navigateur" "$P/navigateur/construire.sh"
construire "programmes de test" "$P/tests/construire.sh"
compiler() { # nom, bibliothèque, programme de proto/tools
  pkg-config --exists "$2" || { avis "$1 : non compilé ($2 absent)"; return; }
  construire "$1" sh -c 'cc -O2 -o "$1.n" "$1.c" $(pkg-config --cflags --libs "$2") -lm && mv "$1.n" "$1"' sh "$P/tools/$3" "$2"
}
compiler "sortie du son (PipeWire)" libpipewire-0.3 son
compiler "bureau macOS complet (SDL)" sdl3 ecran

# ---------------------------------------------------------------- carte graphique
etape "Carte graphique"
src=
if [ -n "$pilote" ]; then
  src=$pilote
  if [ -f "$pilote" ]; then
    src=$T/pilote; mkdir "$src"
    bsdtar -xf "$pilote" -C "$src" --no-same-owner '*Library/GPUBundles/*' || arret "Archive du pilote illisible : $pilote"
  fi
  src=$(find "$src" -type d -path '*GPUBundles/NVMTLDriver.bundle' -prune -print -quit 2>/dev/null); src=${src%/NVMTLDriver.bundle}
  [ -n "$src" ] || arret "NVMTLDriver.bundle introuvable dans $pilote (il faut nullmoth-nvidia-X.tar.gz, pas une version « legacy »)."
elif ! a_pilote && [ -n "$importer" ] && [ -d "${donnees:-/rien}/Library/GPUBundles/NVMTLDriver.bundle" ]; then src=$donnees/Library/GPUBundles
fi
if [ -n "$src" ]; then
  mkdir -p "$B/rootfs/Library/GPUBundles.partiel"
  rsync -a --delete --no-owner --no-group --chmod=u+rwX --exclude='/nvmtl/aircache/*' --exclude='/nvmtl/spvcache/*' "$src/" "$B/rootfs/Library/GPUBundles.partiel/" || arret "Copie du pilote impossible."
  mkdir -p "$B/rootfs/Library/GPUBundles.partiel/nvmtl"/{aircache,spvcache}
  poser rootfs/Library/GPUBundles || arret "Mise en place du pilote impossible."
  find "${B:?}/donnees/gpu" -type f -delete # shaders traduits par le pilote précédent
fi
if a_pilote && [ -e /dev/nvidiactl ]; then ok "pilote Metal NullMoth installé (licence PolyForm Noncommercial : usage non commercial)"
elif a_pilote; then avis "pilote Metal installé, mais pas de carte NVIDIA utilisable ici"
elif [ -e /dev/nvidiactl ]; then
  avis "pas d'accélération. Pour l'ajouter : télécharge nullmoth-nvidia-X.tar.gz sur"
  echo "      https://github.com/nullmoth/nvidia-macos-driver/releases puis ./installer.sh --pilote-gpu ARCHIVE"
else avis "macOS sera dessiné par le processeur"; fi

# ---------------------------------------------------------------- tests
resultat=0
if [ -n "$tests" ]; then
  etape "Tests (environ une minute)"
  SON=0 bash "$P/tests/run-all.sh" 1 >"$B/tests.log" 2>&1; resultat=$?
  if [ $resultat = 0 ]; then ok "$(tail -1 "$B/tests.log")"
  else rate "$(tail -1 "$B/tests.log")"; grep -aA3 'CHEC ' "$B/tests.log" | sed 's/^/      /'; avis "détail : $B/tests.log"; fi
fi

# ---------------------------------------------------------------- menu
if [ -n "$menu" ]; then
  etape "Menu d'applications"
  python3 "$P/tools/menu.py" >"$T/journal" 2>&1 && ok "« Launcher macOS » ajouté" || avis "Launcher non ajouté : $(tail -1 "$T/journal")"
fi
etape "Terminé"
echo "  Ouvre « Launcher macOS » dans ton menu d'applications, ou : $P/tools/app.sh Calculator"
echo "  Le premier démarrage de macOS est plus long (1 à 2 minutes)."
exit $resultat
