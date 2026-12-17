import socket, struct
u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); u.bind(('127.0.0.53', 53))
while True:
    m, a = u.recvfrom(4096); p = 12; n = []
    while m[p]: n.append(m[p + 1:p + 1 + m[p]].decode('latin1').lower()); p += 1 + m[p]
    q = m[12:p + 5]; t = struct.unpack('>H', m[p + 1:p + 3])[0]; nom = '.'.join(n); r = b''; k = 0
    ok = nom == 'exemple.test' or nom in ('imap.exemple.test', 'smtp.exemple.test', 'mail.exemple.test')
    if ok and t == 1: r = b'\xc0\x0c' + struct.pack('>HHIH', 1, 1, 60, 4) + bytes([127, 0, 0, 1]); k = 1
    if nom == 'exemple.test' and t == 15: d = b'\0\x0a\x04mail\xc0\x0c'; r = b'\xc0\x0c' + struct.pack('>HHIH', 15, 1, 60, len(d)) + d; k = 1
    u.sendto(m[:2] + struct.pack('>HHHHH', 0x8180 | (0 if ok else 3), 1, k, 0, 0) + q + r, a)
