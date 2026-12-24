#!/usr/bin/env python3
"""The scene's RSX programs against what the PC's shaders compute.

Runs the code cgcomp made (port/ps3/shaders/*.vpo, *.fpo of the scene: the RSX's own instructions, decoded here, every result
rounded to 32 bits) on random vertices and colours, and compares it with the formulas of port/src/gs/shaders written
out below. What the chip does around the programs (its reciprocal, the interpolation, the depth buffer) is not here.

    python3 port/tests/ps3shaders/check.py
"""
import math
import pathlib
import random
import struct
import sys

SHADERS = pathlib.Path(__file__).resolve().parents[2] / "ps3/shaders"
W, H, ZMAX, BIAS = 512, 448, 16777215.0, -0.5
R = random.Random(1)


def f32(x):
    return struct.unpack("f", struct.pack("f", x))[0]


def load(name):
    b = (SHADERS / name).read_bytes()
    regs, _, nconst, n, _, const_off, ucode = struct.unpack(">HHHHIII", b[4:24])
    internal = {}
    for i in range(nconst):  # rsx_const: name, index, type, internal, count, pad, values
        _, index, _, inside, _, _ = struct.unpack(">IIBBBB", b[const_off + i * 28:const_off + i * 28 + 12])
        if inside:
            internal[index] = struct.unpack(">4f", b[const_off + i * 28 + 12:const_off + i * 28 + 28])
    return [struct.unpack(">4I", b[ucode + i * 16:ucode + i * 16 + 16]) for i in range(n)], internal


VEC = {1: lambda a, b, c: a, 2: lambda a, b, c: a * b, 3: lambda a, b, c: a + c, 4: lambda a, b, c: a * b + c, 9: lambda a, b, c: min(a, b),
       10: lambda a, b, c: max(a, b), 11: lambda a, b, c: float(a < b), 15: lambda a, b, c: float(math.floor(a))}


def run_vp(prog, attrs, consts):
    code, internal = prog
    c = {**consts, **internal}
    tmp, out = [[0.0] * 4 for _ in range(48)], {}
    for d0, d1, d2, d3 in code:
        def src(s):
            kind, idx = s & 3, (s >> 2) & 63
            v = tmp[idx] if kind == 1 else attrs[(d1 >> 8) & 15] if kind == 2 else c[(d1 >> 12) & 1023]
            return [(-1 if s >> 16 & 1 else 1) * v[s >> (14 - 2 * k) & 3] for k in range(4)]
        s0, s1, s2 = (d1 & 255) << 9 | d2 >> 23, d2 >> 6 & 0x1FFFF, (d2 & 63) << 11 | d3 >> 21
        vec = d1 >> 22 & 31
        assert (d0 >> 10 & 7) == 7 and not d0 >> 21 & 7 and not d1 >> 27, "a feature this check does not know"
        res = [f32(VEC[vec](*t)) for t in zip(src(s0), src(s1) if vec in (2, 4, 9, 10, 11) else [0] * 4,
                                              src(s2) if vec in (3, 4) else [0] * 4)]
        mask, to_out, reg = d3 >> 13 & 15, d0 >> 30 & 1, d0 >> 15 & 63
        dst = out.setdefault(d3 >> 2 & 31, [0.0] * 4) if to_out else tmp[reg]
        dst[:] = [res[k] if mask >> (3 - k) & 1 else dst[k] for k in range(4)]
    return out[0], out[7], out[8], out[9]  # position, TEXCOORD0..2


FP = {1: lambda a, b, c: a, 2: lambda a, b, c: a * b, 3: lambda a, b, c: a + b, 4: lambda a, b, c: a * b + c, 8: lambda a, b, c: min(a, b),
      9: lambda a, b, c: max(a, b), 10: lambda a, b, c: float(a < b)}


def run_fp(prog, tex, inputs, flat=False):  # tex: the texture unit and where in it; flat: a rectangle, whose w is 1
    tmp = [[0.0] * 4 for _ in range(48)]
    for words in prog[0]:
        op, s0, s1, s2 = ((x << 16 | x >> 16) & 0xFFFFFFFF for x in words)
        attr = inputs[(op >> 13 & 15) - 4] if (op >> 13 & 15) >= 4 else None

        def src(s):
            assert s & 3 < 2 and not s >> 8 & 1
            v = attr if s & 3 else tmp[s >> 2 & 63]
            return [(-1 if s >> 17 & 1 else 1) * v[s >> (9 + 2 * k) & 3] for k in range(4)]
        code = op >> 24 & 63
        assert code in FP or code in (5, 6, 0x17, 0x18, 0x1A) and not s1 >> 28 & 7
        assert flat or not s2 >> 31, "an input without its perspective correction"
        if code in (0x17, 0x18):
            at = src(s0)
            res = tex(op >> 17 & 15, *[x / (at[3] if code == 0x18 else 1.0) for x in at[:2]])
        elif code in (5, 6):
            res = [f32(dot(src(s0)[:code - 2], src(s1)[:code - 2]))] * 4
        elif code == 0x1A:
            res = [f32(1.0 / src(s0)[0])] * 4
        else:
            res = [f32(FP[code](a, b, c)) for a, b, c in
                   zip(src(s0), src(s1) if code > 1 else [0] * 4, src(s2) if code == 4 else [0] * 4)]
        if op >> 31:
            res = [min(max(x, 0.0), 1.0) for x in res]
        d = tmp[op >> 1 & 63]
        d[:] = [res[k] if op >> (9 + k) & 1 else d[k] for k in range(4)]
    return [min(max(x, 0.0), 1.0) for x in tmp[0]]


# ---- the PC's formulas (vectors and matrices of columns, in double precision)
def mul(m, v):
    return [sum(m[k][i] * v[k] for k in range(4)) for i in range(4)]


def dot(a, b):
    return sum(x * y for x, y in zip(a, b))


def rnd4(lo, hi):
    return [f32(R.uniform(lo, hi)) for _ in range(4)]


def bone(size=1.2, move=30.0):
    return [rnd4(-size, size)[:3] + [0.0] for _ in range(3)] + [rnd4(-move, move)[:3] + [1.0]]


def screen():
    """a camera: x, y around the GS's 2048, 2048; depth over the whole of the buffer; w 20..400"""
    w = rnd4(-1, 1)[:3]
    c = [[f32(2048 * w[i] + R.uniform(-300, 300)), f32(2048 * w[i] + R.uniform(-300, 300)), f32(R.uniform(-1e5, 1e5) * w[i]), w[i]] for i in range(3)]
    k = R.uniform(120, 300)
    return c + [[f32(2048 * k), f32(2048 * k), f32(R.uniform(0.02, 0.98) * ZMAX * k), f32(k)]]


worst = {}


def near(what, got, want, tol):
    err = max(abs(a - b) for a, b in zip(got, want))
    worst[what] = max(worst.get(what, 0.0), err)
    if not err <= tol:
        sys.exit(f"{what}: {list(got)} instead of {list(want)}")


def pixels(pos):  # as the viewport takes it
    return (pos[0] / pos[3] + 1) / 2 * W, (1 - pos[1] / pos[3]) / 2 * H


def common(ox, oy):
    return {24: [2 / W, -2 / H, f32(1 / ZMAX), 1.0], 25: [f32(-1 - ox * 2 / W), f32(1 + oy * 2 / H), f32(BIAS / ZMAX), 0.0], 26: rnd4(0, 2), 30: [0.0] * 4}


def check_pos(name, pos, s, ox, oy):
    near(name + " x, y (pixels)", pixels(pos), (s[0] / s[3] - ox, s[1] / s[3] - oy), 1 / 16)
    if 0 <= s[2] / s[3] <= ZMAX:
        near(name + " depth (steps)", [pos[2] / pos[3] * ZMAX], [s[2] / s[3] + BIAS], 4)


def check_vu0(layer):
    prog, sel = load("vu0.vpo"), {0: (1, 0, 0), 1: (0, .5, 0), 5: (0, .5, .5)}.get(layer, (1, 0, 0))
    a, b, scr = bone(), bone(), screen()
    vu = dict(enumerate(a + b + [rnd4(-9, 9), rnd4(-9, 9)] + [rnd4(-.6, .6) for _ in range(4)] + scr + [rnd4(-1, 1) for _ in range(4)] + [rnd4(0, 255), rnd4(0, 255)]))
    if layer == 2:  # an orthographic camera with w below zero, its depth in and out of range
        for i in range(3):
            vu[14 + i][3] = 0.0
        vu[17][3] = -862.0
        vu[17][2] = f32(R.uniform(-2, 1) * 862 * ZMAX)
    ox, oy = R.randrange(1700, 1900), R.randrange(1700, 1900)
    k = vu[{1: 23, 5: 23}.get(layer, 22)]
    flat = [0.0] * 4 if layer == 3 else [0.0, 0.0, 0.0, f32(k[3] / 128)] if layer == 4 else [f32(x / 128) for x in k]
    c = {**vu, **common(ox, oy), 27: flat, 28: {3: [1 / 128] * 4, 4: [1 / 128] * 3 + [0.0]}.get(layer, [0.0] * 4), 29: list(sel) + [1.0],
         30: [float(layer == 1), 2.0 * (layer == 2), float(layer == 2), 0.0]}
    pos, nrm, st = rnd4(-20, 20), rnd4(-1, 1) if layer in (0, 1, 2, 5) else rnd4(-3, 300), rnd4(0, 1)
    pos[3] = 1.0 if layer == 4 else R.random()
    w = pos[3]
    pa = mul(a, [p - q for p, q in zip(pos[:3], vu[8])] + [1])
    pb = mul(b, [p - q for p, q in zip(pos[:3], vu[9])] + [1])
    s = mul(scr, [y + (x - y) * w for x, y in zip(pa[:3], pb[:3])] + [1])
    out, stq, col, func = run_vp(prog, {0: pos, 2: nrm, 8: st}, c)
    if layer == 2:
        s = [-x for x in s]
        near("vu0 layer 2 x, y (pixels)", pixels(out), (s[0] / s[3] - ox, s[1] / s[3] - oy), 1 / 16)
        near("vu0 layer 2 depth (steps)", [out[2] / out[3] * ZMAX], [min(max(s[2] / s[3] + BIAS, 0), ZMAX)], 4)
    elif s[3] > 5:
        check_pos("vu0", out, s, ox, oy)
    light, light2 = [vu[10 + i][0] for i in range(4)], [vu[10 + i][1] for i in range(4)]
    if layer == 1:
        n = [y + (x - y) * w for x, y in zip(mul(a, nrm[:3] + [0]), mul(b, nrm[:3] + [0]))]
        want = [(dot(light[:3], n[:3]) + light[3]) * .5 + .5, 0.0]
    elif layer == 5:
        want = [dot(light, nrm[:3] + [1]) * .5 + .5, dot(light2, nrm[:3] + [1]) * .5 + .5]
    else:
        want = st[:2]
    near("vu0 texture", stq, want + [1.0, 1.0], 1e-5)
    byte = [min(max(math.floor(x), 0), 255) / 128 for x in nrm]
    near("vu0 colour", col, byte if layer == 3 else byte[:3] + [k[3] / 128] if layer == 4 else [x / 128 for x in k], 1e-6)
    near("vu0 function", func, c[26], 0)


def check_vu46(prog6):
    scr, cam, size = screen(), [rnd4(-.05, .05) for _ in range(4)], f32(R.uniform(.5, 2))
    ox, oy = R.randrange(1700, 1900), R.randrange(1700, 1900)
    c = {**dict(enumerate(scr)), **{12 + i: cam[i] for i in range(4)}, 16: [size, 7.0, 7.0, 7.0], **common(ox, oy), 27: [0.0] * 4, 28: [1 / 128] * 4, 29: [0.0] * 4}
    pos, col, st = rnd4(-40, 40), rnd4(-3, 300), rnd4(-2, 2)
    p = pos[:3] + [1.0]
    if not prog6:
        pos[3] = 1.0
    out, stq, got, func = run_vp(load("vu6.vpo" if prog6 else "vu4.vpo"), {0: pos, 2: col, 8: st}, c)
    if mul(scr, p)[3] > 5:
        check_pos("vu6" if prog6 else "vu4", out, mul(scr, p), ox, oy)
    near("vu4, vu6 texture", stq, ([(x * size + 1) * .5 for x in mul(cam, p)[:2]] if prog6 else st[:2]) + [1.0, 0.0], 1e-5)
    near("vu4, vu6 colour", got, [min(max(math.floor(x), 0), 255) / 128 for x in col], 0)
    near("vu4, vu6 function", func, c[26], 0)


def check_gs():
    c = {24: [2 / W, -2 / H, -1.0, 1.0], 26: rnd4(0, 2), 29: [0, 0, 0, 1.0]}
    pos, rgba, stq = rnd4(0, 448)[:2] + [f32(R.random()), 9.0], [R.randrange(256) for _ in range(4)], rnd4(-3, 3)
    out, tc, col, func = run_vp(load("gs.vpo"), {0: pos, 3: [f32(x / 255) for x in rgba], 8: stq}, c)
    near("gs x, y (pixels)", pixels(out), pos[:2], 1e-4)
    near("gs depth, w", out[2:], [pos[2], 1.0], 0)
    near("gs rest", tc + col + func, stq[:3] + [1.0] + [x / 128 for x in rgba] + c[26], 1e-6)
    # surf.vp as gs_rsx3d.c surface_state has it: the very same place, and with another camera that one's
    ox, oy, turn = 1792.0, 1824.0, [f32(1 + R.random() / 8), f32(R.random() / 8), 0.0, f32(R.random() / 1e4)]
    c.update({0: [1.0, 0.0, 0.0, 0.0], 1: [0.0, 1.0, 0.0, 0.0], 2: [0.0, 0.0, ZMAX, 0.0], 3: [ox, oy, 0.0, 1.0],
              24: [2 / W, -2 / H, 1 / ZMAX, 1.0], 25: [f32(-1 - ox * 2 / W), f32(1 + oy * 2 / H), 0.0, 0.0]})
    same, tc, col, func = run_vp(load("surf.vpo"), {0: pos, 3: [f32(x / 255) for x in rgba], 8: stq}, c)
    near("surf x, y (pixels)", pixels(same), pos[:2], 2e-3)
    near("surf depth, w", same[2:], [pos[2], 1.0], 2e-7)
    near("surf rest", tc + col + func, stq[:3] + [1.0] + [x / 128 for x in rgba] + c[26], 1e-6)
    c[0] = turn
    out, _, _, _ = run_vp(load("surf.vpo"), {0: pos, 3: [0.0] * 4, 8: stq}, c)
    x, y, w = pos[0] * turn[0] + ox, pos[0] * turn[1] + pos[1] + oy, 1 + pos[0] * turn[3]
    near("surf, another camera", pixels(out), [x / w - ox, y / w - oy], 5e-3)


def check_fp():
    """gs.frag's texture functions; colours in bytes, k: 1.0 = 0x80 in a texture from GS memory"""
    mode, tcc, target, premul = R.choice([None, 0, 1, 2, 3]), R.randrange(2), R.randrange(2), R.randrange(2)
    k = 1.0 if target else 255 / 128
    t, v = [R.randrange(256) / 255 for _ in range(4)], [R.randrange(256) for _ in range(4)]
    a, ta = v[3] / 128, t[3] * k
    if mode is None:
        rgb, func, t = [x / 128 for x in v[:3]], (0, 0, 1, 0), [1.0] * 4
    else:
        rgb = [t[i] if mode == 1 else t[i] * v[i] / 128 + (v[3] / 255 if mode > 1 else 0) for i in range(3)]
        if tcc:
            a = {0: ta * a, 1: ta, 2: ta + a, 3: ta}[mode]
        func = ((k, 0, 0) if mode == 0 else (0, k, float(mode == 2))) if tcc else (0, 0, 1)
        func += (128 / 255 if mode > 1 else 0,)
    if premul:
        rgb = [x * a for x in rgb]
    stq = [R.random(), R.random(), R.uniform(.1, 4), float(premul)]

    def tex(unit, x, y):
        near("coordinates", [x, y], [stq[0] / stq[2], stq[1] / stq[2]], 1e-12)
        return t
    col = [1.0] * 3 + [v[3] / 128] if mode == 1 else [x / 128 for x in v]
    near("gs.fp (of 255)", [x * 255 for x in run_fp(load("gs.fpo"), tex, [stq, col, func])], [min(max(x, 0), 1) * 255 for x in rgb + [a]], 1e-3)
    least = [stq[:3] + [0.0], col, list(func[:2]) + [0.0, 0.0]]
    solid = [stq[:3] + [0.0], col, [0.0, 0.0, 1.0, 0.0]]
    near("solid.fp, where it stands in for gs.fp", run_fp(load("solid.fpo"), tex, solid), run_fp(load("gs.fpo"), tex, solid), 0)
    near("short.fp, where it stands in for gs.fp", run_fp(load("short.fpo"), tex, least), run_fp(load("gs.fpo"), tex, least), 0)


def check_table():
    """dclut.frag and outline.frag over a picture of 8 x 8 random bytes (the surfaces are of 512); the table's red is the
    object's number * 8, as ObjOutline_BuildClut makes it"""
    ids = [[R.choice([0, 1, 2, 9, 31, 128, 255]) for _ in range(8)] for _ in range(8)]
    red = [(i * 128 + 127) // 255 << 3 & 255 or 128 for i in range(255)] + [0]
    x, y, down = R.randrange(1, 7), R.randrange(2, 6), R.choice((1, 2))

    def tex(unit, u, v):
        if unit == 1:
            return [red[int(u * 256)] / 255, 0.0, 0.0, 1.0]
        return [0.0, 0.0, 0.0, ids[int(v * 512)][int(u * 512)] / 255]
    stq, func = [(x + .5) / 512, (y + .5) / 512, 1.0, 0.0], [0.0, 255 / 256, .5 / 256, 1 / 512]
    near("table.fp", run_fp(load("table.fpo"), tex, [stq, [0.0] * 4, func])[:1], [red[ids[y][x]] / 255], 1e-6)
    edge = any(red[ids[y][x]] > red[ids[y + b][x + a]] for a, b in ((1, 0), (-1, 0), (0, down), (0, -down)))
    near("edge.fp (of 255)", [c * 255 for c in run_fp(load("edge.fpo"), tex, [stq, [100 / 128] * 3 + [down], [128 / 255] + func[1:]])][:3],
         [100.0 * edge] * 3, 1e-3)


def check_smooth():
    """smooth.fp against FXAA's formula, over a picture of two colours with an edge in any direction, and noise"""
    n, slope, noise = 32, R.uniform(-3, 3), R.choice([0.0, 0.02, 1.0])
    two = [[R.random() for _ in range(3)] for _ in range(2)]
    flat = R.random() < 0.1
    pic = [[[min(max(two[not flat and (x - 16 < (y - 16) * slope)][i] + (0 if flat else R.uniform(-noise, noise)), 0), 1) for i in range(3)] for x in range(n)] for y in range(n)]

    def tex(unit, u, v):
        x, y = u * n - .5, v * n - .5
        x0, y0 = math.floor(x), math.floor(y)
        fx, fy = x - x0, y - y0
        return [sum(pic[y0 + j][x0 + i][k] * (fx if i else 1 - fx) * (fy if j else 1 - fy) for i in (0, 1) for j in (0, 1)) for k in range(3)] + [0.0]
    weight, u, v, t = [43 / 128, 70 / 128, 15 / 128], R.uniform(14, 18) / n, R.uniform(14, 18) / n, 1 / n

    def luma(c):
        return dot(c[:3], weight)

    def two_of(k):
        return [(a + b) / 2 for a, b in zip(tex(0, u + dx * k * t, v + dy * k * t)[:3], tex(0, u - dx * k * t, v - dy * k * t)[:3])]
    nw, ne, sw, se = (luma(tex(0, u + a * t, v + b * t)) for a, b in ((-1, -1), (1, -1), (-1, 1), (1, 1)))
    dx, dy = sw + se - nw - ne, nw + sw - ne - se
    down = 2 * min(abs(dx), abs(dy)) + (nw + ne + sw + se + weight[0]) / 16
    dx, dy = (min(max(d / down, -4), 4) for d in (dx, dy))
    inner, outer = two_of(weight[0]), two_of(1)
    whole = [(a + b) / 2 for a, b in zip(inner, outer)]
    around = [nw, ne, sw, se, luma(tex(0, u, v))]
    if min(abs(luma(whole) - min(around)), abs(luma(whole) - max(around))) < 1e-6 and not flat:
        return  # either is right
    want = whole if min(around) <= luma(whole) <= max(around) or flat else inner
    got = run_fp(load("smooth.fpo"), tex, [[u, v, 1.0, 0.0], weight + [0.5], [t, t, 1 / 16, 4.0]], True)
    near("smooth.fp (of 255)", [c * 255 for c in got], [c * 255 for c in want] + [255], 0.05)


for _ in range(400):
    for n in range(6):
        check_vu0(n)
    check_vu46(0)
    check_vu46(1)
    check_gs()
    check_fp()
    check_fp()
    check_table()
    check_smooth()
for what, err in worst.items():
    print(f"{what}: off by {err:.3g} at most")
print("OK")
