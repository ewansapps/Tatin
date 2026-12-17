"""Langue des messages : le français si le système est en français, l'anglais sinon (OPENMAC_LANGUE=fr ou en l'impose)."""
import os


def _langue():
    e = os.environ.get
    if e('OPENMAC_LANGUE'):
        return e('OPENMAC_LANGUE')
    v = e('LC_ALL') or e('LC_MESSAGES') or e('LANG') or ''
    return v if v in ('', 'C', 'POSIX') or v.startswith('C.') else e('LANGUAGE') or v


FR = _langue().lower().startswith('fr')


def T(fr, en):
    return fr if FR else en
