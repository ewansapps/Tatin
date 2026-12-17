#!/usr/bin/env python3
"""Petit serveur IMAP + SMTP de test, en mémoire, sur 127.0.0.1 (aucun envoi réel)."""
import re, socketserver, sys, threading, time, email.utils
IMAP, SMTP = int(sys.argv[1]), int(sys.argv[2])
L = open(sys.argv[3], 'a', buffering=1)
V = threading.RLock()
def msg(i, de, sujet, corps, typ='text/plain; charset=utf-8'):
    return (f'From: {de}\r\nTo: Essai <essai@exemple.test>\r\nSubject: {sujet}\r\nDate: {email.utils.formatdate(time.time() - 3600 * i)}\r\n'
            f'Message-ID: <m{i}@exemple.test>\r\nMIME-Version: 1.0\r\nContent-Type: {typ}\r\nContent-Transfer-Encoding: 8bit\r\n\r\n{corps}\r\n').encode()
B = {n: {'v': 1000 + k, 'n': 1, 'm': []} for k, n in enumerate(['INBOX', 'Sent', 'Drafts', 'Trash', 'Junk', 'Archive'])}
ATTR = {'Sent': '\\Sent', 'Drafts': '\\Drafts', 'Trash': '\\Trash', 'Junk': '\\Junk', 'Archive': '\\Archive'}
def ajoute(b, brut, fl=()):
    with V:
        B[b]['m'].append({'u': B[b]['n'], 'b': brut, 'f': set(fl), 'd': time.time()}); B[b]['n'] += 1
        return B[b]['n'] - 1
ajoute('INBOX', msg(3, 'Alice <alice@exemple.test>', 'Bonjour', 'Bonjour, ceci est un message simple avec des accents : éàç.'))
ajoute('INBOX', msg(2, 'Bob <bob@exemple.test>', 'Message en HTML', '<html><body><h1 style="color:#0a7">Titre vert</h1><p>Un <b>message</b> en <i>HTML</i>.</p></body></html>', 'text/html; charset=utf-8'))
ajoute('INBOX', msg(1, 'Chloe <chloe@exemple.test>', 'Troisieme message', 'Le dernier.'))
def dec(s): return s.decode('utf-8', 'replace')
def q(s): return 'NIL' if s is None else '"' + str(s).replace('\\', '\\\\').replace('"', '\\"') + '"'
def tete(b): return b.split(b'\r\n\r\n', 1)[0] + b'\r\n\r\n'
def corps(b): return (b.split(b'\r\n\r\n', 1) + [b''])[1]
def adr(v):
    r = [f'({q(n or None)} NIL {q(a.split("@")[0])} {q(a.split("@")[-1])})' for n, a in email.utils.getaddresses([v])] if v else []
    return '(' + ''.join(r) + ')' if r else 'NIL'
def structure(p, ext):
    if p.is_multipart(): return '(' + ''.join(structure(x, ext) for x in p.get_payload()) + f' {q(p.get_content_subtype().upper())}' + (f' ("BOUNDARY" {q(p.get_boundary())}) NIL NIL NIL' if ext else '') + ')'
    par = [(k, v) for k, v in (p.get_params() or [])[1:]]
    d = p.get_payload() or ''
    r = f'({q(p.get_content_maintype().upper())} {q(p.get_content_subtype().upper())} ' + ('(' + ' '.join(f'{q(k.upper())} {q(v)}' for k, v in par) + ')' if par else 'NIL') + f' NIL NIL {q((p.get("Content-Transfer-Encoding") or "7BIT").upper())} {len(d.encode("utf-8", "surrogateescape"))}'
    if p.get_content_maintype() == 'text': r += f' {d.count(chr(10))}'
    return r + (' NIL NIL NIL NIL' if ext else '') + ')'
def section(b, s):
    s = s.upper()
    if s == '': return b
    if s == 'HEADER': return tete(b)
    if s == 'TEXT': return corps(b)
    m = re.match(r'HEADER\.FIELDS(\.NOT)? \((.*)\)', s)
    if m:
        noms = m[2].replace('"', '').split(); r = b''
        for l in re.split(rb'\r\n(?![ \t])', tete(b)[:-4]):
            if (l.split(b':')[0].decode().upper() in noms) != bool(m[1]): r += l + b'\r\n'
        return r + b'\r\n'
    p = email.message_from_bytes(b)
    for x in re.match(r'[\d.]*', s)[0].strip('.').split('.'):
        if p.is_multipart(): p = p.get_payload()[int(x) - 1]
    if s.endswith('MIME'): return tete(p.as_bytes().replace(b'\n', b'\r\n'))
    return corps(b) if not email.message_from_bytes(b).is_multipart() else p.get_payload().encode('utf-8', 'surrogateescape').replace(b'\r\n', b'\n').replace(b'\n', b'\r\n')
class Imap(socketserver.StreamRequestHandler):
    def env(s, t):
        t = t if isinstance(t, bytes) else t.encode()
        L.write('I> ' + dec(t)[:300].replace('\r\n', ' | ') + '\n'); s.wfile.write(t + b'\r\n')
    def lire(s):
        r = b''
        while True:
            l = s.rfile.readline()
            if not l: return None
            r += l.rstrip(b'\r\n')
            m = re.search(rb'\{(\d+)(\+?)\}$', r)
            if not m: return r
            if not m[2]: s.wfile.write(b'+ OK\r\n')
            r = r[:m.start()] + b'\0%d\0' % len(s.lit); s.lit.append(s.rfile.read(int(m[1])))
    def arg(s, a): # liste des mots, chaînes et littéraux
        return [s.lit[int(x[1:-1])].decode('utf-8', 'replace') if x[0] == '\0' else x[1:-1] if x[0] == '"' else x for x in re.findall(r'"(?:[^"\\]|\\.)*"|\0\d+\0|\([^)]*\)|[^\s]+', a)]
    def ens(s, e, uid):
        ms = s.b['m']; der = (ms[-1]['u'] if uid else len(ms)) if ms else 0; r = []
        for i, m in enumerate(ms, 1):
            x = m['u'] if uid else i
            for p in e.split(','):
                a, _, z = p.partition(':'); z = z or a; a, z = [der if c == '*' else int(c) for c in (a, z)]
                if min(a, z) <= x <= max(a, z): r.append((i, m)); break
        return r
    def drap(s, m): return '(' + ' '.join(sorted(m['f'])) + ')'
    def fetch(s, e, quoi, uid):
        quoi = quoi.strip()
        if quoi.startswith('('): quoi = quoi[1:-1]
        quoi = {'ALL': 'FLAGS INTERNALDATE RFC822.SIZE ENVELOPE', 'FAST': 'FLAGS INTERNALDATE RFC822.SIZE', 'FULL': 'FLAGS INTERNALDATE RFC822.SIZE ENVELOPE BODY'}.get(quoi.upper(), quoi)
        it = re.findall(r'BODY(?:\.PEEK)?\[[^\]]*\](?:<\d+\.\d+>)?|[\w.]+', quoi, re.I)
        for i, m in s.ens(e, uid):
            b, r = m['b'], []
            if uid and 'UID' not in [x.upper() for x in it]: r.append(f'UID {m["u"]}'.encode())
            for x in it:
                X = x.upper()
                if X == 'UID': r.append(f'UID {m["u"]}'.encode())
                elif X == 'FLAGS': r.append(('FLAGS ' + s.drap(m)).encode())
                elif X == 'INTERNALDATE': r.append(('INTERNALDATE "' + time.strftime('%d-%b-%Y %H:%M:%S +0000', time.gmtime(m['d'])) + '"').encode())
                elif X == 'RFC822.SIZE': r.append(f'RFC822.SIZE {len(b)}'.encode())
                elif X == 'ENVELOPE':
                    h = email.message_from_bytes(b); f = h['From']
                    r.append(('ENVELOPE (' + ' '.join([q(h['Date']), q(h['Subject']), adr(f), adr(h['Sender'] or f), adr(h['Reply-To'] or f), adr(h['To']), adr(h['Cc']), adr(h['Bcc']), q(h['In-Reply-To']), q(h['Message-ID'])]) + ')').encode())
                elif X in ('BODYSTRUCTURE', 'BODY'): r.append((X + ' ' + structure(email.message_from_bytes(b), X != 'BODY')).encode('utf-8', 'surrogateescape'))
                elif X in ('RFC822', 'RFC822.HEADER', 'RFC822.TEXT') or '[' in X:
                    g = re.match(r'BODY(\.PEEK)?\[(.*)\](?:<(\d+)\.(\d+)>)?', x, re.I)
                    d = section(b, g[2] if g else {'RFC822': '', 'RFC822.HEADER': 'HEADER', 'RFC822.TEXT': 'TEXT'}[X]); n = x if not g else f'BODY[{g[2]}]'
                    if g and g[3]: d = d[int(g[3]):int(g[3]) + int(g[4])]; n += f'<{g[3]}>'
                    if g and not g[1]: m['f'].add('\\Seen')
                    r.append(f'{n} {{{len(d)}}}\r\n'.encode() + d)
            s.env(f'* {i} FETCH ('.encode() + b' '.join(r) + b')')
    def handle(s):
        s.b = None; s.lit = []; L.write(f'I connexion {s.client_address}\n')
        CAP = 'IMAP4rev1 LITERAL+ IDLE NAMESPACE UIDPLUS SPECIAL-USE MOVE ID AUTH=PLAIN'
        s.env(f'* OK [CAPABILITY {CAP}] essai')
        while True:
            s.lit = []
            l = s.lire()
            if l is None: L.write('I fin\n'); return
            l = dec(l); L.write('I< ' + re.sub(r'(?i)(login \S+|plain) .*', r'\1 ***', l) + '\n')
            t, _, r = l.partition(' '); c, _, a = r.partition(' '); c = c.upper(); uid = c == 'UID'
            if uid: c, _, a = a.partition(' '); c = c.upper()
            ok = 'OK'; fin = c + ' fait'
            try:
                with V: ok, fin = s.faire(t, c, a, uid, CAP) or (ok, fin)
            except Exception as x: ok, fin = 'BAD', repr(x); L.write('I! ' + repr(x) + '\n')
            if c == 'IDLE':
                s.env('+ attente'); n = len(s.b['m']); s.connection.settimeout(1)
                while True:
                    try:
                        d = s.connection.recv(64)
                        break
                    except TimeoutError:
                        if len(s.b['m']) != n: n = len(s.b['m']); s.env(f'* {n} EXISTS')
                s.connection.settimeout(None)
                if not d: return
            s.env(f'{t} {ok} {fin}')
            if c == 'LOGOUT': return
    def faire(s, t, c, a, uid, CAP):
        if c == 'CAPABILITY': s.env('* CAPABILITY ' + CAP)
        elif c == 'ID': s.env('* ID ("name" "essai")')
        elif c == 'LOGIN':
            g = s.arg(a); return ('OK', f'[CAPABILITY {CAP}] connecté') if g[1] == 'secret' else ('NO', '[AUTHENTICATIONFAILED] refusé')
        elif c == 'AUTHENTICATE':
            import base64
            x = a.split(); d = x[1] if len(x) > 1 else None
            if not d: s.wfile.write(b'+ \r\n'); d = dec(s.rfile.readline())
            return ('OK', 'connecté') if base64.b64decode(d).split(b'\0')[2] == b'secret' else ('NO', '[AUTHENTICATIONFAILED] refusé')
        elif c == 'NAMESPACE': s.env('* NAMESPACE (("" "/")) NIL NIL')
        elif c in ('LIST', 'LSUB', 'XLIST'):
            g = [x for x in s.arg(re.sub(r'(?i)return \(.*\)$', '', a)) if not x.startswith('(')]
            if g[-1] == '': s.env(f'* {c} (\\Noselect) "/" ""')
            else:
                p = re.compile(re.escape(g[0] + g[-1]).replace(r'\*', '.*').replace('%', '[^/]*') + '$', re.I)
                for n in B:
                    if p.match(n): s.env(f'* {c} (\\HasNoChildren{" " + ATTR[n] if n in ATTR else ""}) "/" "{n}"')
        elif c in ('SELECT', 'EXAMINE'):
            n = s.nom(a)
            if not n: return 'NO', 'inconnue'
            s.b = B[n]; s.env('* FLAGS (\\Answered \\Flagged \\Deleted \\Seen \\Draft)'); s.env('* OK [PERMANENTFLAGS (\\Answered \\Flagged \\Deleted \\Seen \\Draft \\*)] ok')
            s.env(f'* {len(s.b["m"])} EXISTS'); s.env('* 0 RECENT'); s.env(f'* OK [UIDVALIDITY {s.b["v"]}] ok'); s.env(f'* OK [UIDNEXT {s.b["n"]}] ok')
            return 'OK', '[READ-WRITE] fait' if c == 'SELECT' else '[READ-ONLY] fait'
        elif c == 'STATUS':
            n = s.nom(a); b = B[n]; val = {'MESSAGES': len(b['m']), 'RECENT': 0, 'UIDNEXT': b['n'], 'UIDVALIDITY': b['v'], 'UNSEEN': sum('\\Seen' not in m['f'] for m in b['m']), 'SIZE': 0}
            s.env(f'* STATUS "{n}" (' + ' '.join(f'{k} {val[k]}' for k in re.search(r'\(([^)]*)\)$', a)[1].upper().split() if k in val) + ')')
        elif c == 'CREATE': B.setdefault(s.arg(a)[0].strip('/'), {'v': int(time.time()), 'n': 1, 'm': []})
        elif c == 'FETCH': e, _, w = a.partition(' '); s.fetch(e, w, uid)
        elif c == 'SEARCH':
            r = list(enumerate(s.b['m'], 1)); u = re.search(r'UID ([\d:*,]+)', a, re.I)
            if u: r = s.ens(u[1], True)
            A = a.upper()
            for k, f in (('SEEN', '\\Seen'), ('DELETED', '\\Deleted'), ('FLAGGED', '\\Flagged'), ('ANSWERED', '\\Answered')):
                if re.search(rf'\bUN{k}\b|NOT {k}\b', A): r = [x for x in r if f not in x[1]['f']]
                elif re.search(rf'\b{k}\b', A): r = [x for x in r if f in x[1]['f']]
            h = re.search(r'HEADER "?MESSAGE-ID"? (\S+)', a, re.I)
            if h: v = s.arg(h[1])[0].encode(); r = [x for x in r if v in x[1]['b']]
            s.env('* SEARCH' + ''.join(f' {m["u"] if uid else i}' for i, m in r))
        elif c == 'STORE':
            e, op, f = a.split(' ', 2); f = set(f.strip('()').split())
            for i, m in s.ens(e, uid):
                m['f'] = m['f'] | f if op[0] == '+' else m['f'] - f if op[0] == '-' else f
                if 'SILENT' not in op.upper(): s.env(f'* {i} FETCH (' + (f'UID {m["u"]} ' if uid else '') + f'FLAGS {s.drap(m)})')
        elif c in ('COPY', 'MOVE'):
            e, _, d = a.partition(' '); d = s.nom(d)
            if not d: return 'NO', '[TRYCREATE] inconnue'
            x = s.ens(e, uid); n = [ajoute(d, m['b'], m['f']) for _, m in x]; cu = f'[COPYUID {B[d]["v"]} {",".join(str(m["u"]) for _, m in x)} {",".join(map(str, n))}]'
            if c == 'MOVE': s.env('* OK ' + cu); s.oter([m for _, m in x])
            return 'OK', cu + ' fait'
        elif c == 'EXPUNGE': s.oter([m for _, m in (s.ens(a, True) if uid else list(enumerate(s.b['m'], 1))) if '\\Deleted' in m['f']])
        elif c == 'APPEND':
            g = s.arg(a); n = s.nom(a); f = re.search(r'\(([^)]*)\)', a)
            if not n: return 'NO', '[TRYCREATE] inconnue'
            return 'OK', f'[APPENDUID {B[n]["v"]} {ajoute(n, s.lit[-1], f[1].split() if f else ())}] fait'
        elif c in ('NOOP', 'CHECK', 'CLOSE', 'UNSELECT', 'SUBSCRIBE', 'UNSUBSCRIBE', 'IDLE'): pass
        elif c == 'LOGOUT': s.env('* BYE au revoir')
        else: return 'BAD', 'inconnu'
    def nom(s, a):
        n = s.arg(a)[0]; return next((x for x in B if x.lower() == n.lower()), None)
    def oter(s, ms):
        for m in ms: i = s.b['m'].index(m) + 1; s.b['m'].pop(i - 1); s.env(f'* {i} EXPUNGE')
class Smtp(socketserver.StreamRequestHandler):
    def env(s, t): L.write('S> ' + t + '\n'); s.wfile.write(t.encode() + b'\r\n')
    def handle(s):
        s.env('220 essai ESMTP')
        while True:
            l = dec(s.rfile.readline())
            if not l: return
            c = l.split()[0].upper() if l.split() else ''; L.write('S< ' + (l.strip() if c != 'AUTH' else 'AUTH ***') + '\n')
            if c == 'EHLO': s.env('250-essai'); s.env('250-AUTH PLAIN LOGIN'); s.env('250-8BITMIME'); s.env('250 SIZE 50000000')
            elif c == 'AUTH':
                p = l.split()
                if p[1].upper() == 'LOGIN':
                    if len(p) < 3: s.env('334 VXNlcm5hbWU6'); s.rfile.readline()
                    s.env('334 UGFzc3dvcmQ6'); s.rfile.readline()
                elif len(p) < 3: s.env('334 '); s.rfile.readline()
                s.env('235 ok')
            elif c == 'DATA':
                s.env('354 allez'); d = b''
                while True:
                    x = s.rfile.readline()
                    if x in (b'.\r\n', b''): break
                    d += x[1:] if x.startswith(b'..') else x
                ajoute('INBOX', d); L.write('S message recu :\n' + dec(d) + '\n---\n'); s.env('250 ok')
            elif c == 'QUIT': s.env('221 au revoir'); return
            else: s.env('250 ok')
class Srv(socketserver.ThreadingTCPServer): allow_reuse_address = daemon_threads = True
threading.Thread(target=Srv(('127.0.0.1', SMTP), Smtp).serve_forever, daemon=True).start()
import ssl, os
D = os.path.dirname(os.path.abspath(__file__)); X = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER); X.load_cert_chain(D + '/cert.pem', D + '/cle.pem')
class Chiffre(Srv):
    def finish_request(s, r, a):
        try: r = X.wrap_socket(r, server_side=True); L.write(f'TLS {r.version()} port {s.server_address[1]}\n')
        except Exception as e: L.write(f'TLS refuse : {e!r}\n'); return
        s.RequestHandlerClass(r, a, s); r.close()
if os.environ.get('TLS'):
    threading.Thread(target=Chiffre(('127.0.0.1', 465), Smtp).serve_forever, daemon=True).start()
    Chiffre(('127.0.0.1', 993), Imap).serve_forever()
Srv(('127.0.0.1', IMAP), Imap).serve_forever()
