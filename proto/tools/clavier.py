#!/usr/bin/env python3
"""Donne à macOS la disposition de clavier de Linux : tools/clavier.py com.apple.HIToolbox.plist (avant cfprefsd).

Sans réglage, macOS prend le clavier français d'Apple. Une disposition choisie dans macOS (Réglages Système) est respectée :
on ne remplace que celle que ce programme a lui-même posée (clé openmac-clavier)."""
import os, plistlib, re, subprocess, sys
from pathlib import Path

# numéros relevés dans macOS 26 (tests/clavier.c)
NUMEROS = {'French': 1, 'British': 2, 'German': 3, 'Belgian': 6, 'Swedish - Pro': 7, 'Danish': 9, 'Portuguese': 10, 'Norwegian': 12,
           'Finnish': 17, 'Swiss French': 18, 'Swiss German': 19, 'Dutch': 26, 'Irish': 50, 'French-PC': 60, 'Canadian - CSA': 80,
           'Spanish - ISO': 87, 'Latin American': 89, 'Austrian': 92, 'Brazilian-ABNT2': 128, 'Italian - Pro': 223, 'British-PC': 250,
           'U.S.': 0, 'ABC': 252, 'USInternational-PC': 15000, 'Dvorak': 16300, 'Colemak': 12825, 'CanadianFrench-PC': -19336,
           'Polish Pro': 30788, 'Czech': -14193, 'Czech-QWERTY': 30778, 'Slovak': -11013, 'Slovak-QWERTY': 30779, 'Hungarian': 30763,
           'Estonian': 30764, 'Latvian': 30765, 'Lithuanian': 30761, 'Icelandic': -21, 'Croatian-PC': -69, 'Slovenian': -66,
           'Serbian-Latin': -19521, 'Romanian-Standard': -38, 'Turkish-QWERTY-PC': -36, 'Serbian': 19521, 'Macedonian': 19523,
           'Bulgarian': 19528, 'Byelorussian': 19517, 'RussianWin': 19458, 'Ukrainian-PC': -2354, 'Greek': -18944, 'Hebrew-PC': -18433,
           'Arabic PC': -17921}
# disposition xkb, puis disposition(variante) -> macOS ; toute autre : U.S.
CLAVIERS = {'fr': 'French-PC', 'fr(mac)': 'French', 'be': 'Belgian', 'ch': 'Swiss German', 'ch(fr)': 'Swiss French', 'de': 'German', 'at': 'Austrian',
            'ca': 'CanadianFrench-PC', 'ca(multix)': 'Canadian - CSA', 'ca(eng)': 'U.S.', 'us(intl)': 'USInternational-PC',
            'us(altgr-intl)': 'USInternational-PC', 'us(dvorak)': 'Dvorak', 'us(colemak)': 'Colemak', 'gb': 'British-PC', 'gb(mac)': 'British',
            'ie': 'Irish', 'es': 'Spanish - ISO', 'latam': 'Latin American', 'it': 'Italian - Pro', 'pt': 'Portuguese', 'br': 'Brazilian-ABNT2',
            'nl': 'Dutch', 'dk': 'Danish', 'no': 'Norwegian', 'fi': 'Finnish', 'se': 'Swedish - Pro', 'is': 'Icelandic', 'pl': 'Polish Pro',
            'cz': 'Czech', 'cz(qwerty)': 'Czech-QWERTY', 'sk': 'Slovak', 'sk(qwerty)': 'Slovak-QWERTY', 'hu': 'Hungarian', 'ee': 'Estonian',
            'lv': 'Latvian', 'lt': 'Lithuanian', 'hr': 'Croatian-PC', 'si': 'Slovenian', 'ro': 'Romanian-Standard', 'tr': 'Turkish-QWERTY-PC',
            'rs': 'Serbian', 'rs(latin)': 'Serbian-Latin', 'mk': 'Macedonian', 'bg': 'Bulgarian', 'by': 'Byelorussian', 'ru': 'RussianWin',
            'ua': 'Ukrainian-PC', 'gr': 'Greek', 'il': 'Hebrew-PC', 'ara': 'Arabic PC'}
NON_LATINS = {'Serbian', 'Macedonian', 'Bulgarian', 'Byelorussian', 'RussianWin', 'Ukrainian-PC', 'Greek', 'Hebrew-PC', 'Arabic PC'}


def source(nom):
    return {'InputSourceKind': 'Keyboard Layout', 'KeyboardLayout Name': nom, 'KeyboardLayout ID': NUMEROS[nom]}


def de_linux(plan):
    """Disposition macOS d'après le texte xkb (première disposition de « pc+fr(variante)+inet… », ou « pc_fr… »)."""
    m = re.search(r'xkb_symbols\s+"[^"]*?pc[^"+_]*[+_]([a-z]+)(\([^)"]*\))?', plan)
    return m and (CLAVIERS.get(m[1] + (m[2] or '')) or CLAVIERS.get(m[1], 'U.S.'))


def main(f):
    f = Path(f)
    try:
        d = plistlib.loads(f.read_bytes())
    except FileNotFoundError:
        d = {}
    actuel = [s.get('KeyboardLayout Name') for s in d.get('AppleSelectedInputSources', [])]
    if actuel and actuel != [d.get('openmac-clavier')]:
        return print('disposition choisie dans macOS :', actuel, file=sys.stderr)
    try:
        plan = subprocess.run([Path(__file__).with_name('fenetres'), '--clavier'], capture_output=True, text=True, timeout=5).stdout
    except (OSError, subprocess.TimeoutExpired):
        plan = ''
    nom = de_linux(plan) or (None if actuel else 'U.S.')
    print('disposition de Linux ->', nom, file=sys.stderr)
    if not nom or actuel == [nom]:
        return
    autres = [source('ABC')] if nom in NON_LATINS else []
    d.update({'AppleSelectedInputSources': [source(nom)], 'AppleEnabledInputSources': [source(nom), *autres], 'AppleInputSourceHistory': [source(nom), *autres],
              'AppleCurrentKeyboardLayoutInputSourceID': 'com.apple.keylayout.' + {'U.S.': 'US'}.get(nom, nom.replace(' ', '')), 'openmac-clavier': nom})
    f.parent.mkdir(parents=True, exist_ok=True)
    n = f.with_name(f.name + '.n')
    n.write_bytes(plistlib.dumps(d, fmt=plistlib.FMT_BINARY))
    os.replace(n, f)


if __name__ == '__main__':
    main(sys.argv[1])
