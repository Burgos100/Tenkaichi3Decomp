"""compare.py <a: little-endian floats> <b> <b's order: < or >> <least signal-to-difference, dB> [wav to write b to]"""
import array, math, struct, sys
def load(path, order):
    v = array.array("f", open(path, "rb").read())
    if order == ">":
        v.byteswap()
    return v
a, b = load(sys.argv[1], "<"), load(sys.argv[2], sys.argv[3])
assert len(a) == len(b) and len(a) > 0, "lengths differ"
power = sum(x * x for x in a)
noise = sum((x - y) ** 2 for x, y in zip(a, b))
worst = max(abs(x - y) for x, y in zip(a, b)) * 32768
snr = 10 * math.log10(power / noise) if noise else 999
print("level %.1f dB, difference: %.1f dB under the signal, at most %.2f of 32768" % (10 * math.log10(power / len(a)), snr, worst))
if len(sys.argv) > 5:
    pcm = array.array("h", (int(x * 32767) for x in b)).tobytes()
    with open(sys.argv[5], "wb") as f:
        f.write(b"RIFF" + struct.pack("<I", 36 + len(pcm)) + b"WAVEfmt " + struct.pack("<IHHIIHH", 16, 1, 2, 48000, 192000, 4, 16) + b"data" + struct.pack("<I", len(pcm)) + pcm)
sys.exit(snr < float(sys.argv[4]))
