#!/usr/bin/env python3
"""Résolution de noms pour les programmes macOS : tient la place de mDNSResponder.

Côté macOS : protocole de /var/run/mDNSResponder (dnssd_ipc.h, dnssd_clientstub.c
d'Apple, sources ouvertes) ; loader/net.c relie ce chemin à une socket abstraite.
Côté Linux : questions DNS ordinaires au serveur de /etc/resolv.conf.
Gérés : requêtes d'adresses (getaddrinfo) et d'enregistrements, connexion
partagée, annulation. Parcours du réseau local (Bonjour) : accepté, sans réponse.
"""
import os, random, socket, struct, sys, threading, time
CHEMIN = b'\0om/private/var/run/mDNSResponder'
TRACE = os.environ.get('DNS_TRACE')
ADD, INTERMEDIAIRES, SANS_INUTILE, PLUS = 0x2, 0x1000, 0x8000, 0x1
NOM_ABSENT, REC_ABSENT, DELAI, NON_GERE = -65538, -65554, -65568, -65544
A, CNAME, AAAA = 1, 5, 28

def serveurs():
    try: l = [x.split()[1] for x in open('/etc/resolv.conf') if x.startswith('nameserver') and len(x.split()) > 1]
    except OSError: l = []
    return l or ['127.0.0.53']
def ipv6_utilisable():
    try: return any(l.split()[0] == '0' * 32 and l.split()[1] == '00' and l.split()[9] != 'lo' for l in open('/proc/net/ipv6_route'))
    except OSError: return False

def code_nom(n):
    r = b''
    for e in [x for x in n.rstrip('.').split('.') if x]:
        b = e.encode('ascii') if e.isascii() else e.encode('idna')
        if len(b) > 63: raise ValueError(n)
        r += bytes([len(b)]) + b
    return r + b'\0'
def lit_nom(m, p):
    """nom (octets non compressés, texte, position suivante)"""
    brut, txt, suite, n = b'', [], None, 0
    while True:
        l = m[p]
        if l & 0xc0 == 0xc0:
            if suite is None: suite = p + 2
            p = (l & 0x3f) << 8 | m[p + 1]; n += 1
            if n > 40: raise ValueError('boucle')
            continue
        brut += m[p:p + 1 + l]; p += 1 + l
        if not l: return brut, '.'.join(txt) + '.', suite if suite is not None else p
        txt.append(brut[-l:].decode('latin1'))

cache, vc = {}, threading.Lock()
def question(nom, typ, cls=1):
    """[(nom, type, classe, données, ttl)], code de réponse ; None : pas de réponse"""
    cle = nom.rstrip('.').lower(), typ, cls
    if cle[0] == 'localhost' and typ in (A, AAAA): return [('localhost.', typ, 1, socket.inet_pton(socket.AF_INET if typ == A else socket.AF_INET6, '127.0.0.1' if typ == A else '::1'), 60)], 0
    with vc:
        c = cache.get(cle)
        if c and c[0] > time.monotonic(): return c[1]
    ident = random.SystemRandom().randrange(65536)
    q = code_nom(nom) + struct.pack('>HH', typ, cls)
    req = struct.pack('>HHHHHH', ident, 0x0100, 1, 0, 0, 1) + q + b'\0' + struct.pack('>HHIH', 41, 1232, 0, 0)
    for essai in range(2):
        for s in serveurs():
            fam = socket.AF_INET6 if ':' in s else socket.AF_INET
            try:
                with socket.socket(fam, socket.SOCK_DGRAM) as u:
                    u.settimeout(3); u.connect((s.split('%')[0], 53)); u.send(req); m = u.recv(65535)
                if len(m) < 12 or m[:2] != req[:2]: continue
                if m[2] & 2: # tronquée : reprise en TCP
                    with socket.create_connection((s, 53), 4) as t:
                        t.sendall(struct.pack('>H', len(req)) + req); f = t.makefile('rb'); m = f.read(struct.unpack('>H', f.read(2))[0])
                r = analyse(m)
                if r[1] == 2 and essai == 0: continue
                with vc:
                    if len(cache) > 2000: cache.clear()
                    cache[cle] = time.monotonic() + max(5, min([x[4] for x in r[0]] + [300 if r[0] else 20])), r
                return r
            except (OSError, ValueError, IndexError, struct.error): continue
    return None
def analyse(m):
    _, fl, qd, an, _, _ = struct.unpack('>HHHHHH', m[:12])
    p, r = 12, []
    for _ in range(qd): p = lit_nom(m, p)[2] + 4
    for _ in range(an):
        _, nom, p = lit_nom(m, p)
        typ, cls, ttl, n = struct.unpack('>HHIH', m[p:p + 10]); p += 10
        d = m[p:p + n]
        # noms contenus dans les données : décompressés
        if typ in (2, CNAME, 12, 39): d = lit_nom(m, p)[0]
        elif typ == 15: d = d[:2] + lit_nom(m, p + 2)[0]
        elif typ == 33: d = d[:6] + lit_nom(m, p + 6)[0]
        elif typ == 6:
            a, _, q2 = lit_nom(m, p); b, _, q3 = lit_nom(m, q2); d = a + b + m[q3:q3 + 20]
        r.append((nom, typ, cls, d, ttl)); p += n
    return r, fl & 15

class Client:
    def __init__(self, s): self.s, self.v, self.annules = s, threading.Lock(), set()
    def lire(self, n):
        b, fds = b'', []
        while len(b) < n:
            d, anc, _, _ = self.s.recvmsg(n - len(b), socket.CMSG_SPACE(16))
            for lv, ty, x in anc:
                if lv == socket.SOL_SOCKET and ty == socket.SCM_RIGHTS: fds += list(struct.unpack(f'{len(x) // 4}i', x[:len(x) // 4 * 4]))
            if not d: raise EOFError
            b += d
        return b, fds
    def repondre(self, op, ctx, corps):
        with self.v:
            if ctx in self.annules: return
            self.s.sendall(struct.pack('>IIII', 1, len(corps), 0, op) + ctx + struct.pack('>I', 0) + corps)
    def servir(self):
        try:
            while True:
                h, f1 = self.lire(28)
                ver, n, _, op = struct.unpack('>IIII', h[:16]); ctx = h[16:24]
                if ver != 1 or n > 70000: return
                d, f2 = self.lire(n) if n else (b'', []); fds = f1 + f2
                if op == 63: self.annules.add(ctx); continue
                self.annules.discard(ctx)
                if fds: d = d.split(b'\0', 1)[1] # chemin de retour, vide
                err, suite = self.traiter(op, ctx, d)
                b = struct.pack('>i', err)
                if fds:
                    with socket.socket(fileno=fds[0]) as e: e.sendall(b)
                    for x in fds[1:]: os.close(x)
                else:
                    with self.v: self.s.sendall(b)
                if suite: threading.Thread(target=self.garde, args=(suite,), daemon=True).start()
        except (EOFError, OSError, ValueError, IndexError, struct.error): pass
        finally:
            with self.v: self.s.close()
    def garde(self, f):
        try: f()
        except (OSError, ValueError): pass
    def traiter(self, op, ctx, d):
        if op in (1, 19): return 0, None
        if op == 13:
            nom = d.split(b'\0')[0]
            if nom != b'DaemonVersion': return NON_GERE, None
            return 0, lambda: self.brut(struct.pack('>II', 4, 28810000))
        if op == 8:
            fl, ifi = struct.unpack('>II', d[:8]); nom, r = d[8:].split(b'\0', 1); typ, cls = struct.unpack('>HH', r[:4])
            return 0, lambda: self.chercher(68, ctx, fl, nom.decode(), [typ], cls)
        if op == 15:
            fl, ifi, proto = struct.unpack('>III', d[:12]); nom = d[12:].split(b'\0')[0].decode()
            return 0, lambda: self.chercher(72, ctx, fl, nom, [t for t, b in ((AAAA, 2), (A, 1)) if not proto & 3 or proto & b], 1)
        if op in (4, 5, 6, 7, 2, 3, 10, 11): return 0, None # Bonjour : pas d'annonces
        return NON_GERE, None
    def brut(self, b):
        with self.v: self.s.sendall(b)
    def chercher(self, op, ctx, fl, nom, types, cls):
        # une réponse par type, dès qu'elle est connue
        def un(typ):
            local = nom.rstrip('.').lower().endswith('.local')
            r = ([], 3) if local or (typ == AAAA and fl & SANS_INUTILE and not ipv6_utilisable()) else question(nom, typ, cls)
            if TRACE: print(nom, typ, r and (len(r[0]), r[1]), file=sys.stderr, flush=True)
            recs = [x for x in (r[0] if r else []) if x[1] == typ or typ == 255 or (x[1] == CNAME and op == 68 and fl & INTERMEDIAIRES)]
            c = b''
            def corps(f, e, n, t, k, dn, ttl): return struct.pack('>IIi', f, 0, e) + n.encode('latin1') + b'\0' + struct.pack('>HHH', t, k, len(dn)) + dn + struct.pack('>I', ttl)
            for x in recs: self.repondre(op, ctx, corps(ADD, 0, *x))
            if not any(x[1] == typ or typ == 255 for x in recs):
                err = DELAI if r is None else NOM_ABSENT if r[1] == 3 and not local else REC_ABSENT
                if fl & INTERMEDIAIRES or r is None or op == 72: self.repondre(op, ctx, corps(ADD, REC_ABSENT if err == NOM_ABSENT else err, nom.rstrip('.') + '.', typ, cls, b'', 60))
        fils = [threading.Thread(target=self.garde, args=(lambda t=t: un(t),), daemon=True) for t in types]
        for f in fils: f.start()

s = socket.socket(socket.AF_UNIX)
try: s.bind(CHEMIN)
except OSError: sys.exit('résolveur : déjà lancé')
s.listen(64)
moi = os.getuid()
while True:
    c, _ = s.accept()
    if struct.unpack('3i', c.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))[1] != moi: c.close(); continue
    threading.Thread(target=Client(c).servir, daemon=True).start()
