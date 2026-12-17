#!/usr/bin/env python3
"""Convertit l'écran partagé en PNG (moitié de la taille) : capture.py FICHIER SORTIE.png"""
import struct, sys, zlib
d = open(sys.argv[1], 'rb').read()
_, _, w, h, pas, pos, n = struct.unpack('<6IQ', d[:32])
print('écran', w, h, 'images', n)
if not w: sys.exit(1)
pos = pos or 64
raw = bytearray()
for y in range(0, h - 1, 2):
    row = d[pos + y * pas:pos + y * pas + w * 4]
    line = bytearray(w // 2 * 3)
    line[0::3], line[1::3], line[2::3] = row[2::8], row[1::8], row[0::8]
    raw += b'\0' + line
def c(t, b): return struct.pack('>I', len(b)) + t + b + struct.pack('>I', zlib.crc32(t + b))
open(sys.argv[2], 'wb').write(b'\x89PNG\r\n\x1a\n' + c(b'IHDR', struct.pack('>IIBBBBB', w // 2, h // 2, 8, 2, 0, 0, 0))
                              + c(b'IDAT', zlib.compress(bytes(raw))) + c(b'IEND', b''))
