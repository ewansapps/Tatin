# Langue des messages (à inclure) : le français si le système est en français, l'anglais sinon.
# OPENMAC_LANGUE=fr ou en l'impose. T "texte français" "English text" affiche la bonne version.
_l=${LC_ALL:-${LC_MESSAGES:-${LANG:-}}}
case $_l in ''|C|POSIX|C.*) ;; *) _l=${LANGUAGE:-$_l} ;; esac
case ${OPENMAC_LANGUE:-$_l} in [fF][rR]*) FR=1 ;; *) FR= ;; esac
T() { if [ -n "$FR" ]; then printf '%s\n' "$1"; else printf '%s\n' "$2"; fi; }
