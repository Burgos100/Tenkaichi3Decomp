import subprocess
import sys

addr = int(sys.argv[1], 16)
out = subprocess.run(["/usr/local/ps3dev/ppu/bin/ppu-nm", "-n", "port/build/ps3/bt3.elf"],
                     cwd="/home/renzo/BT3Test/Tenkaichi3PS3", capture_output=True, text=True).stdout
best = None
for line in out.splitlines():
    parts = line.split()
    if len(parts) >= 3:
        try:
            a = int(parts[0], 16)
        except ValueError:
            continue
        if a <= addr and (best is None or a > best[0]):
            best = (a, parts[2])
if best:
    print("nearest: %08x %s +0x%x" % (best[0], best[1], addr - best[0]))
else:
    print("no symbol below", hex(addr))
