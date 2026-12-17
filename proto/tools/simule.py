#!/usr/bin/env python3
"""Simule la visionneuse : glisse la fenêtre de tests/fenetre.c par sa barre de
titre, clique dedans, tape A puis Maj+A. Usage : simule.py ÉCRAN PRÉFIXE
(copies PRÉFIXE-avant.bin et PRÉFIXE-apres.bin). À lancer fenêtre affichée."""
import os, shutil, struct, sys, time
T = '/tmp/openmac-entrees'
if not os.path.exists(T): os.mkfifo(T, 0o600)
fd = os.open(T, os.O_RDWR | os.O_NONBLOCK)
def ev(t, x=0, y=0, c=0):
    os.write(fd, struct.pack('<IiiI', t, x, y, c)); time.sleep(0.03)
shutil.copy(sys.argv[1], sys.argv[2] + '-avant.bin')
for i in range(12): ev(1, 300 + i * 20, 300 + i * 14)
ev(1, 600, 466); ev(2, 600, 466)
for i in range(1, 21): ev(1, 600 + i * 20, 466 - i * 10)
time.sleep(0.3); ev(3, 1000, 266); time.sleep(0.5)
ev(1, 900, 400); ev(2, 900, 400); ev(3, 900, 400); time.sleep(0.5)
ev(4); ev(5); ev(4, c=56); ev(4); ev(5); ev(5, c=56)
time.sleep(2)
shutil.copy(sys.argv[1], sys.argv[2] + '-apres.bin')
