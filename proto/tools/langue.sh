# Langue des messages (à inclure) : le français si le système est en français, l'anglais sinon.
# OPENMAC_LANGUE=fr ou en l'impose. T "texte français" "English text" affiche la bonne version.
_l=${LC_ALL:-${LC_MESSAGES:-${LANG:-}}}
case $_l in ''|C|POSIX|C.*) ;; *) _l=${LANGUAGE:-$_l} ;; esac
case ${OPENMAC_LANGUE:-$_l} in [fF][rR]*) FR=1 ;; *) FR= ;; esac
T() { if [ -n "$FR" ]; then printf '%s\n' "$1"; else printf '%s\n' "$2"; fi; }

# Langue de macOS, d'après celle du système : langue des messages, et région des formats (LC_TIME) ; sans réglage : en_US.
# OPENMAC_LANGUE accepte aussi « de », « pt_BR »… La session (session.sh) fixe ces valeurs pour toutes ses applications.
langue_mac() {
  [ -z "$MAC_LANGUES" ] || return 0
  _l=${OPENMAC_LANGUE:-$_l}; _l=${_l%%:*}; _l=${_l%%[.@]*}; case $_l in ''|C|POSIX) _l=en_US ;; esac
  _f=${LC_ALL:-${LC_TIME:-$LANG}}; _f=${_f%%[.@]*}
  _p=${_l%%[_-]*}; case $_p in no) _p=nb ;; esac
  case $_l in *[_-]*) _r=${_l#*[_-]} ;; *) case $_f in *_*) _r=${_f#*_} ;; *) _r= ;; esac ;; esac
  case $_f in *_*) _f=${_f#*_} ;; *) _f=$_r ;; esac
  case $_p-$_r in zh-TW|zh-HK|zh-MO) _p=zh-Hant ;; zh-*) _p=zh-Hans ;; esac
  # sans traduction dans la langue demandée, une application s'affiche en anglais
  MAC_LANGUES="($_p${_r:+-$_r}"; case $_p in fr|en) ;; *) MAC_LANGUES="$MAC_LANGUES,en-US" ;; esac; MAC_LANGUES="$MAC_LANGUES)"
  MAC_LOCALE=$_p${_f:+_$_f}; _p=${_p%%-*}; MAC_LANG=en_US.UTF-8
  for _x in "${_p}_$_r" "${_p}_$_f"; do [ -d "$1/usr/share/locale/$_x.UTF-8" ] && MAC_LANG=$_x.UTF-8; done # programmes Unix de macOS
  export MAC_LANGUES MAC_LOCALE MAC_LANG
}
