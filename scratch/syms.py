import subprocess
import sys

lo = int(sys.argv[1], 16)
hi = int(sys.argv[2], 16)
out = subprocess.run(["/usr/local/ps3dev/ppu/bin/ppu-nm", "-n", "port/build/ps3/bt3.elf"],
                     cwd="/home/renzo/BT3Test/Tenkaichi3PS3", capture_output=True, text=True).stdout
for line in out.splitlines():
    parts = line.split()
    if len(parts) >= 3:
        try:
            a = int(parts[0], 16)
        except ValueError:
            continue
        if lo <= a < hi:
            print(line)
