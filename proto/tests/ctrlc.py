"""Vrai Ctrl+C tapé dans un pseudo-terminal pendant tools/bureau.sh : durée d'arrêt et processus restants."""
import os, pty, select, subprocess, sys, time
attente = int(sys.argv[1]) if len(sys.argv) > 1 else 60
pid, fd = pty.fork()
if pid == 0: os.execvp('tools/bureau.sh', ['tools/bureau.sh', *(sys.argv[2:] or ['TextEdit'])])
def lire(d):
    f = time.time() + d
    while time.time() < f:
        if select.select([fd], [], [], .1)[0]:
            try: os.read(fd, 4096)
            except OSError: return
def n(): return sum(l.startswith('./openmac ') for l in subprocess.run(['ps', '-eo', 'args'], capture_output=True, text=True).stdout.splitlines())
lire(attente); avant = n(); t = time.time(); os.write(fd, b'\x03')
while time.time() - t < 40 and not os.waitpid(pid, os.WNOHANG)[0]: lire(.1)
d = time.time() - t; time.sleep(1); print(f'{avant} processus, arrêt en {d:.1f} s, restants : {n()}')
