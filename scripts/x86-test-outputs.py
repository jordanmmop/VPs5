#!/usr/bin/env python3
"""Expected outputs of the v0.7 x86-64 test programs (tests/x86/src/vector.c
and calls.c), computed here independently of the emulator and of the host CPU.

The programs are written so that every floating-point operation is exact
(small integers, multiples of 0.25, truncated quotients far from integers),
so integer arithmetic in Python gives the exact expected output.
v0.8 adds gpu.c (graphics commands, own rasterizer) and v0.9 shaders.c
(pixel shaders: own interpreter of the integer part of the PVS instruction
set, written from docs/gpu-shaders.md, not from the C++ code). v0.10 adds
rdna.c: PVS branches and loops, and the RDNA 2 shaders of tests/rdna computed
from their LLVM IR source (float32 arithmetic emulated exactly). v0.11 adds
compute.c (compute shaders) and v0.12 graphics.c (graphics pipeline: own
rasterizer with 8 subpixel bits, barycentrics, v_interp_* with exact FMA). v0.13 adds scene3d (clipping,
indices, depth test and blending; the clipping counts on stderr); v0.14 its clipping (rejection, guard band)
and gbuffer (several targets, depth written by the shader, face culling).
v0.15 adds sampling (the project's sampler), v0.16 mipmaps (quads 2 x 2 with helper lanes, levels, implicit level
of detail, bias), v0.17 derivatives (exchanges between the lanes of the quads, image_sample_d).
Usage: scripts/x86-test-outputs.py [vector|calls|gpu|shaders|rdna|compute|graphics|scene3d|gbuffer|sampling|mipmaps|
                                    derivatives]
       (all by default)
"""
import sys

M64 = (1 << 64) - 1
M32 = (1 << 32) - 1


def tdiv(a, b):
    """C division: truncation toward zero."""
    q = abs(a) // abs(b)
    return q if (a >= 0) == (b >= 0) else -q


def tmod(a, b):
    return a - tdiv(a, b) * b


def line(label, v):
    return f"{label}{'-' if v < 0 else ''}{abs(v)}\n"


def vector():
    out = ""
    n = 64
    b = [[(k * 5 + j * 11) % 13 - 6 for j in range(n)] for k in range(n)]
    matrix = 0
    for rnd in range(40):
        a = [[(i * 7 + k * 3 + rnd) % 17 - 8 for k in range(n)] for i in range(n)]
        for i in range(n):
            ai = a[i]
            for j in range(n):
                c = sum(ai[k] * b[k][j] for k in range(n))
                matrix += c * ((i ^ j) & 7)
    out += line("produits de matrices : ", matrix)

    # Values are multiples of 0.25: work in quarters (x4) to stay in integers.
    x4 = [i for i in range(1024)]  # X[i] * 4
    y = [i % 7 - 3 for i in range(1024)]
    dot16 = 0  # dot * 16
    for r in range(200):
        dot16 += 4 * sum(x4[i] * y[i] for i in range(1024))
        x4[r] += 4
    assert dot16 % 4 == 0
    out += line("produit scalaire x4 : ", dot16 // 4)

    s = list(range(1, 9))
    acc = [0] * 8
    for _ in range(300000):
        for l in range(8):
            v = s[l]
            v ^= (v << 13) & M32
            v ^= v >> 17
            v ^= (v << 5) & M32
            s[l] = v
            acc[l] = (acc[l] + v) & M32
    lanes = 0
    for l in range(8):
        lanes = (lanes * 31 + acc[l]) & M64
    out += line("xorshift 8 voies : ", lanes - (1 << 64) if lanes >= 1 << 63 else lanes)

    q = [i * 37 % 100003 for i in range(4096)]
    quotients = 0
    for r in range(20):
        d = 3 + r
        lane = [0] * 8
        for i in range(4096):
            lane[i % 8] = (lane[i % 8] + q[i] // d) & M32  # 32-bit lanes (values stay small)
        quotients += sum(lane)
    out += line("quotients tronques : ", quotients)
    return out


def calls():
    out = ""
    divisors = [i * 7 + 3 for i in range(16)]
    sdivisors = [-(i * 3 + 2) if i & 1 else i * 5 + 1 for i in range(8)]

    a, b = 0, 1
    for _ in range(24):
        a, b = b, a + b
    out += line("fib(24) : ", a)

    from math import gcd
    g = 0
    for x in range(1, 301):
        for y in range(1, 301):
            g += gcd(x * 7919, y * 104729)
    out += line("somme des pgcd : ", g & M64)

    mp = 0
    for i in range(3000):
        mp += pow(i + 2, i * 13 + 7, 1000000007 - divisors[i & 15])
    out += line("puissances modulaires : ", mp & M64)

    sd = 0
    for x in range(-20000, 20001):
        d = sdivisors[x & 7]
        sd += tdiv(x, d) * 3 + tmod(x, d)
        sd += tdiv(x * 17, d)
    out += line("divisions signees : ", sd)

    seed = 88172645463325252
    values = []
    for _ in range(6000):
        seed = (seed * 6364136223846793005 + 1442695040888963407) & M64
        values.append(seed >> 20)
    values.sort()
    srt = 0
    for i in range(6000):
        srt = (srt * 1000003 + values[i] % divisors[i & 15]) & M64
    out += line("tri par pointeur de fonction : ", srt - (1 << 64) if srt >= 1 << 63 else srt)

    acc, steps = 1, 2  # PUSH 1, PUSH 2000
    for _ in range(2000):
        acc = acc * 7 % 1000003
        steps += 10  # SWAP PUSH MUL PUSH MOD SWAP PUSH SUB DUP JNZ
    steps += 1  # HALT
    out += line("machine a pile : ", acc * 1000000 + steps)

    x = 1
    for i in range(400000):
        k = (x ^ i) & 3
        if k == 0:
            x = (x + 12345) & M64
        elif k == 1:
            x = ((x ^ (x >> 7)) * 31) & M64
        elif k == 2:
            x = ((x << 9) | (x >> 55)) & M64
        else:
            x = (x - (x >> 3)) & M64
    out += line("appels par table : ", x - (1 << 64) if x >= 1 << 63 else x)
    return out


# --- gpu (v0.8): independent implementation of the PVG rules (src/gpu/GpuCommands.h) ---
def rasterize(a, b, c, width, height):
    """Pixels whose centre (x + 1/2, y + 1/2) is inside triangle a, b, c (1/16 pixel
    coordinates); a centre on an edge belongs to it for a top edge (horizontal,
    triangle below it) or a left edge (triangle on its right)."""
    def cross(p, q, x, y):  # > 0: (x, y) on the left of p -> q, in a y-down frame seen as math axes
        return (q[0] - p[0]) * (y - p[1]) - (q[1] - p[1]) * (x - p[0])
    if cross(a, b, c[0], c[1]) == 0:
        return
    if cross(a, b, c[0], c[1]) < 0:
        b, c = c, b
    edges = [(b, c), (c, a), (a, b)]
    def owns(p, q):  # top edge or left edge, for this orientation
        dy, dx = q[1] - p[1], q[0] - p[0]
        return dy < 0 or (dy == 0 and dx > 0)
    xs = [a[0], b[0], c[0]]
    ys = [a[1], b[1], c[1]]
    x0 = max(0, (min(xs) - 8 + 15) // 16)
    x1 = min(width - 1, (max(xs) - 8) // 16)
    y0 = max(0, (min(ys) - 8 + 15) // 16)
    y1 = min(height - 1, (max(ys) - 8) // 16)
    for py in range(y0, y1 + 1):
        cy = 16 * py + 8
        for px in range(x0, x1 + 1):
            cx = 16 * px + 8
            ok = True
            for p, q in edges:
                e = cross(p, q, cx, cy)
                if e < 0 or (e == 0 and not owns(p, q)):
                    ok = False
                    break
            if ok:
                yield px, py


def fnv(data):
    h = 0xcbf29ce484222325
    for byte in data:
        h = ((h ^ byte) * 0x100000001b3) & M64
    return h


class Surface:
    def __init__(self, w, h):
        self.w, self.h = w, h
        self.px = [0] * (w * h)  # 0xAABBGGRR words
    def clear(self, x, y, w, h, rgba):
        for j in range(y, y + h):
            for i in range(x, x + w):
                self.px[j * self.w + i] = rgba
    def flat(self, verts):
        for t in range(0, len(verts), 3):
            a, b, c = verts[t], verts[t + 1], verts[t + 2]
            for x, y in rasterize(a, b, c, self.w, self.h):
                self.px[y * self.w + x] = a[2]
    def bytes(self):
        out = bytearray()
        for v in self.px:
            out += v.to_bytes(4, "little")
        return out


def rgba(r, g, b, a):
    return r | g << 8 | b << 16 | a << 24


def gpu():
    out = ""
    state = [0x9E3779B97F4A7C15]
    def nxt(st):
        st[0] = (st[0] * 6364136223846793005 + 1442695040888963407) & M64
        return st[0] >> 33
    def coord(st, lo, hi):
        c = lo * 16 + nxt(st) % ((hi - lo) * 16)
        k = nxt(st) % 3
        if k == 0:
            c = (c >> 4) * 16 + 8
        if k == 1:
            c = (c >> 4) * 16
        return c
    def colour(st):
        r = nxt(st) & 255
        g = nxt(st) & 255
        b = nxt(st) & 255
        return rgba(r, g, b, 255)

    s0 = Surface(256, 256)
    s0.clear(0, 0, 256, 256, rgba(16, 24, 48, 255))
    verts = []
    for _ in range(3 * 200):
        x = coord(state, -32, 288)
        y = coord(state, -32, 288)
        verts.append((x, y, colour(state)))
    s0.flat(verts)
    for y in range(32):
        for x in range(32):
            s0.px[(8 + y) * 256 + 8 + x] = rgba(240, 240, 240, 255) if (x // 4 + y // 4) & 1 else rgba(40, 40, 40, 255)
    block = [[s0.px[(8 + y) * 256 + 8 + x] for x in range(64)] for y in range(64)]
    for y in range(64):
        for x in range(64):
            s0.px[(180 + y) * 256 + 180 + x] = block[y][x]
    out += "soumission 1 : 0\n"
    out += f"scene (256x256, 200 triangles) : {fnv(s0.bytes())}\n"

    cols, rows, cell = 16, 9, 20 * 16
    gx, gy = {}, {}
    for y in range(rows + 1):
        for x in range(cols + 1):
            inner = 0 < x < cols and 0 < y < rows
            jx = jy = 0
            if inner:
                jx = nxt(state) % 161 - 80
                jy = nxt(state) % 161 - 80
            gx[y * (cols + 1) + x] = x * cell + jx
            gy[y * (cols + 1) + x] = y * cell + jy
    mesh = []
    for y in range(rows):
        for x in range(cols):
            a = y * (cols + 1) + x
            b, c, d = a + 1, a + cols + 2, a + cols + 1
            odd = (x + y) & 1
            for tri in ((a, b, c if odd else d), (a if odd else b, c, d)):
                col = colour(state)
                mesh += [(gx[v], gy[v], col) for v in tri]
    s1 = Surface(320, 180)
    s1.clear(0, 0, 320, 180, rgba(0, 0, 0, 255))
    s1.flat(mesh)
    out += "soumission 2 : 0\n"
    out += f"maillage (320x180, 288 triangles) : {fnv(s1.bytes())}\n"
    out += "soumission 3 (degrade 128x128) : 0\n"

    hashes = []
    for index in range(2):
        st = [1000 + index]
        s = Surface(64, 64)
        s.clear(0, 0, 64, 64, rgba(0, 0, 0, 255))
        v = []
        for _ in range(3 * 60):
            x = coord(st, -8, 72)
            y = coord(st, -8, 72)
            v.append((x, y, colour(st)))
        s.flat(v)
        hashes.append(fnv(s.bytes()))
    out += "threads : 0\n"
    out += f"surface 3 (thread 1) : {hashes[0]}\n"
    out += f"surface 4 (thread 2) : {hashes[1]}\n"
    out += "paquet inconnu : -22\nadresse invalide : -14\nsurface deja creee : -22\n"
    return out


# --- shaders (v0.9): integer part of the PVS instruction set (docs/gpu-shaders.md) ---
def s32(v):
    return v - (1 << 32) if v & 0x80000000 else v


PVS_BINARY = {
    0x10: lambda a, b: (a + b) & M32,
    0x11: lambda a, b: (a - b) & M32,
    0x12: lambda a, b: (a * b) & M32,
    0x13: lambda a, b: a & b,
    0x14: lambda a, b: a | b,
    0x15: lambda a, b: a ^ b,
    0x16: lambda a, b: (a << (b & 31)) & M32,
    0x17: lambda a, b: a >> (b & 31),
    0x18: lambda a, b: (s32(a) >> (b & 31)) & M32,
    0x19: lambda a, b: a if s32(a) <= s32(b) else b,
    0x1A: lambda a, b: b if s32(a) < s32(b) else a,
    0x1B: lambda a, b: a // b if b else 0,
    0x1C: lambda a, b: a % b if b else 0,
    0x1D: lambda a, b: int(s32(a) < s32(b)),
    0x1E: lambda a, b: int(a < b),
    0x1F: lambda a, b: int(a == b),
}


def pvs_unroll(code):
    """[(op, d, a, b, imm)] with REP n ... ENDREP expanded."""
    out, body, count = [], None, 0
    for ins in code:
        op = ins[0]
        if op == 0x60:
            body, count = [], ins[4]
        elif op == 0x61:
            out += body * count
            body = None
        elif body is not None:
            body.append(ins)
        else:
            out.append(ins)
    return out


def pvs_run(code, x, y, tri, flat, consts, tex):
    """One pixel: returns the colour, or None if discarded."""
    r = [0] * 32
    r[0], r[1], r[2], r[3] = x, y, tri, flat
    r[10:18] = consts
    colour, discarded = flat, False
    for op, d, a, b, imm in code:
        bv = imm if b == 0xFF else r[b]
        if op == 0x01:
            r[d] = imm
        elif op == 0x02:
            r[d] = r[a]
        elif op in PVS_BINARY:
            r[d] = PVS_BINARY[op](r[a], bv)
        elif op == 0x20:
            r[d] = r[b] if r[a] else r[imm]
        elif op == 0x40:
            r[d] = tex(imm, r[a], r[b])
        elif op == 0x50:
            colour = r[a]
        elif op == 0x52:
            discarded = discarded or r[a] != 0
        elif op != 0x00:
            raise ValueError(f"opcode 0x{op:02X} hors de la partie entiere")
    return None if discarded else colour


def draw_program(dst, code, textures, consts, verts):
    code = pvs_unroll(code)
    def tex(slot, x, y):
        t = textures[slot]
        return 0 if t is None else t.px[(y % t.h) * t.w + x % t.w]
    for t in range(0, len(verts), 3):
        a = verts[t]
        for x, y in rasterize(verts[t], verts[t + 1], verts[t + 2], dst.w, dst.h):
            c = pvs_run(code, x, y, t // 3, a[2], consts, tex)
            if c is not None:
                dst.px[y * dst.w + x] = c


def shaders():
    out = ""
    st = [0x5EED5EED12345678]
    def nxt():
        st[0] = (st[0] * 6364136223846793005 + 1442695040888963407) & M64
        return st[0] >> 33
    def cover(w, h, a, b, extra, full):
        v = []
        if full:
            v = [(0, 0, a), (w * 16, 0, a), (0, h * 16, a), (w * 16, 0, b), (w * 16, h * 16, b), (0, h * 16, b)]
        for _ in range(extra):
            c = (nxt() | 0xFF000000) & M32
            for _ in range(3):
                x = nxt() % ((w + 20) * 16) - 160
                y = nxt() % ((h + 20) * 16) - 160
                v.append((x, y, c))
        return v
    IMM = 0xFF
    k1 = [37, 91, 0x00F0F0F0, 0, 0, 0, 0, 0]

    # 1. integer pattern
    s0 = Surface(128, 96)
    p1 = [(0x12, 20, 0, 10, 0), (0x12, 21, 1, 11, 0), (0x15, 22, 20, 21, 0), (0x17, 22, 22, IMM, 3),
          (0x13, 22, 22, 12, 0), (0x16, 23, 2, IMM, 20), (0x15, 22, 22, 23, 0), (0x15, 22, 22, 3, 0), (0x50, 0, 22, 0, 0)]
    draw_program(s0, p1, [None] * 4, k1, cover(128, 96, 0xFF102030, 0xFF405060, 10, True))
    out += f"soumission 1 : 0\nmotif entier (128x96) : {fnv(s0.bytes())}\n"

    # 2. textures, wrapping
    s1 = Surface(13, 7)
    s1.px = [nxt() & M32 for _ in range(13 * 7)]
    s2 = Surface(160, 120)
    s2.clear(0, 0, 160, 120, 0xFF000000)
    p2 = [(0x12, 20, 0, IMM, 3), (0x10, 20, 20, 10, 0), (0x15, 21, 1, 0, 0), (0x16, 21, 21, IMM, 1), (0x40, 22, 20, 21, 0),
          (0x40, 23, 1, 0, 1), (0x1E, 24, 0, 1, 0), (0x20, 25, 24, 22, 23), (0x50, 0, 25, 0, 0)]
    draw_program(s2, p2, [s1, s0, None, None], [0xFFFFFFF0, 0, 0, 0, 0, 0, 0, 0], cover(160, 120, 0, 0, 0, True))
    out += f"soumission 2 : 0\ntextures (160x120) : {fnv(s2.bytes())}\n"

    # 3. discard
    p3 = [(0x15, 20, 0, 1, 0), (0x13, 20, 20, IMM, 4), (0x52, 0, 20, 0, 0), (0x13, 21, 3, IMM, 0x00FFFFFF),
          (0x14, 21, 21, IMM, 0x80000000), (0x50, 0, 21, 0, 0)]
    draw_program(s2, p3, [None] * 4, k1, cover(160, 120, 0, 0, 12, False))
    out += f"soumission 3 : 0\ndiscard (160x120) : {fnv(s2.bytes())}\n"

    # 4. fixed-point Mandelbrot
    pal = Surface(16, 1)
    pal.px = [0xFF000000 | (i * 16) | ((255 - i * 16) << 8) | ((i * 37 & 255) << 16) for i in range(16)]
    s3 = Surface(96, 64)
    body = [(0x12, 24, 20, 20, 0), (0x18, 24, 24, IMM, 12), (0x12, 25, 21, 21, 0), (0x18, 25, 25, IMM, 12),
            (0x12, 26, 20, 21, 0), (0x18, 26, 26, IMM, 11), (0x10, 21, 26, 30, 0), (0x11, 20, 24, 25, 0),
            (0x10, 20, 20, 29, 0), (0x10, 27, 24, 25, 0), (0x1D, 28, 14, 27, 0), (0x14, 23, 23, 28, 0),
            (0x15, 28, 23, IMM, 1), (0x10, 22, 22, 28, 0)]
    p4 = [(0x12, 29, 0, 10, 0), (0x10, 29, 29, 11, 0), (0x12, 30, 1, 12, 0), (0x10, 30, 30, 13, 0),
          (0x60, 0, 0, 0, 20)] + body + [(0x61, 0, 0, 0, 0), (0x40, 24, 22, 31, 0), (0x50, 0, 24, 0, 0)]
    k4 = [128, (-9011) & M32, 128, (-4096) & M32, 4 << 12, 0, 0, 0]
    draw_program(s3, p4, [pal, None, None, None], k4, cover(96, 64, 0, 0, 0, True))
    out += f"soumission 4 : 0\nmandelbrot (96x64, 20 iterations) : {fnv(s3.bytes())}\n"

    # 5. float program: not read back
    out += "soumission 5 (flottant, non relu) : 0\nsoumission 6 : 0\n"

    # 6. animation, 48 frames
    s5 = Surface(64, 48)
    p6 = [(0x10, 20, 0, 10, 0), (0x16, 21, 10, IMM, 1), (0x11, 21, 1, 21, 0), (0x15, 22, 20, 21, 0),
          (0x17, 22, 22, IMM, 2), (0x10, 22, 22, 2, 0), (0x40, 23, 22, 31, 0), (0x50, 0, 23, 0, 0)]
    frames = bytearray()
    for f in range(48):
        draw_program(s5, p6, [pal, None, None, None], [f, 0, 0, 0, 0, 0, 0, 0], cover(64, 48, 0, 0, 0, True))
        frames += s5.bytes()
    out += f"images presentees : 48\nanimation (48 images 64x48) : {fnv(frames)}\n"
    out += ("programme non charge : -22\ntexture = destination : -22\nprogramme invalide : -22\n"
            "presentation sans surface : -22\n")
    return out


# --- rdna (v0.10): PVS control flow, and the project's RDNA 2 shaders computed from their LLVM IR source ---
import math
import struct
from fractions import Fraction


def f32(x):
    """Rounds a Python float (double) to float32. Exact float32 arithmetic for + - * / of float32
    operands: the double result rounded again to float32 is the correctly rounded float32 result."""
    return struct.unpack("<f", struct.pack("<f", x))[0]


def pvs_run_flow(code, x, y, tri, flat, consts, tex):
    """PVS with IF / ELSE / ENDIF, LOOP / BREAK / ENDLOOP (written from docs/gpu-shaders.md)."""
    target, stack = {}, []
    for i, (op, d, a, b, imm) in enumerate(code):
        if op in (0x62, 0x65):
            stack.append(i)
        elif op == 0x63:
            target[stack[-1]] = i + 1      # IF -> first instruction of the ELSE part
            stack[-1] = i
        elif op == 0x64:
            target[stack.pop()] = i        # IF or ELSE -> ENDIF
        elif op == 0x67:
            start = stack.pop()
            target[start] = i              # LOOP -> ENDLOOP
            target[i] = start
            for j in range(start, i):
                if code[j][0] == 0x66 and j not in target:
                    target[j] = i          # BREAK of this loop -> ENDLOOP
    r = [0] * 32
    r[0], r[1], r[2], r[3] = x, y, tri, flat
    r[10:18] = consts
    colour, counters, pc = flat, [], 0
    while pc < len(code):
        op, d, a, b, imm = code[pc]
        bv = imm if b == 0xFF else r[b]
        if op == 0x62:
            if r[a] == 0:
                pc = target[pc]
                continue
        elif op == 0x63:
            pc = target[pc]
            continue
        elif op == 0x65:
            counters.append(0)
        elif op == 0x66:
            if r[a] != 0:
                counters.pop()
                pc = target[pc] + 1
                continue
        elif op == 0x67:
            counters[-1] += 1
            if counters[-1] < code[target[pc]][4]:
                pc = target[pc] + 1
                continue
            counters.pop()
        elif op == 0x01:
            r[d] = imm
        elif op in PVS_BINARY:
            r[d] = PVS_BINARY[op](r[a], bv)
        elif op == 0x40:
            r[d] = tex(imm, r[a], r[b])
        elif op == 0x50:
            colour = r[a]
        elif op not in (0x00, 0x64):
            raise ValueError(f"opcode 0x{op:02X}")
        pc += 1
    return colour


def outf(channels):
    c = 0
    for k, v in enumerate(channels):
        if v != v or v < 0:
            v = 0.0
        if v > 1:
            v = 1.0
        c |= int(round(f32(v * 255.0))) << (8 * k)  # round(): halves to even
    return c


def rdna():
    out = ""
    st = [0xC0FFEE1234567]
    def nxt():
        st[0] = (st[0] * 6364136223846793005 + 1442695040888963407) & M64
        return st[0] >> 33
    W, H = 64, 48
    palette = Surface(16, 1)
    palette.px = [0xFF000000 | (i * 16) | ((255 - i * 16) << 8) | ((i * 37 & 255) << 16) for i in range(16)]
    ta = Surface(29, 17)
    ta.px = [nxt() & M32 for _ in range(29 * 17)]
    tb = Surface(7, 5)
    tb.px = [nxt() & M32 for _ in range(7 * 5)]
    quad = [(0, 0, 0xFF3060A0), (64 * 16, 0, 0xFF00FF00), (0, 48 * 16, 0xFFFF0000),
            (64 * 16, 0, 0x80A0C0E0), (64 * 16, 48 * 16, 0xFFFFFFFF), (0, 48 * 16, 0x00000000)]
    # Triangle and flat colour of each pixel of the 64 x 48 quad (top-left rule on the diagonal).
    owner = {}
    for t in range(2):
        for x, y in rasterize(quad[3 * t], quad[3 * t + 1], quad[3 * t + 2], W, H):
            owner[(x, y)] = (t, quad[3 * t][2])
    def texel(surface, x, y):  # image_load: 0 outside
        return surface.px[y * surface.w + x] if 0 <= x < surface.w and 0 <= y < surface.h else 0
    def unorm(surface, x, y, c):
        return f32(((texel(surface, x, y) >> (8 * c)) & 0xFF) / 255.0)
    def image(shader):
        data = bytearray()
        for y in range(H):
            for x in range(W):
                t, flat = owner[(x, y)]
                data += (shader(x, y, t, flat) & M32).to_bytes(4, "little")
        return data
    out += "creation : 0\n"

    # 1. PVS Mandelbrot with LOOP / BREAK
    IMM = 0xFF
    mandel = [(0x12, 29, 0, IMM, 160), (0x10, 29, 29, IMM, (-9400) & M32), (0x12, 30, 1, IMM, 170),
              (0x10, 30, 30, IMM, (-4096) & M32), (0x65, 0, 0, 0, 64), (0x12, 24, 20, 20, 0), (0x18, 24, 24, IMM, 12),
              (0x12, 25, 21, 21, 0), (0x18, 25, 25, IMM, 12), (0x10, 27, 24, 25, 0), (0x1D, 28, 27, IMM, 4 << 12),
              (0x1F, 28, 28, IMM, 0), (0x66, 0, 28, 0, 0), (0x12, 26, 20, 21, 0), (0x18, 26, 26, IMM, 11),
              (0x10, 21, 26, 30, 0), (0x11, 20, 24, 25, 0), (0x10, 20, 20, 29, 0), (0x10, 22, 22, IMM, 1),
              (0x67, 0, 0, 0, 0), (0x12, 22, 22, IMM, 0x00030507), (0x14, 22, 22, IMM, 0xFF000000), (0x50, 0, 22, 0, 0)]
    out += f"PVS mandelbrot (LOOP 64 + BREAK) : {fnv(image(lambda x, y, t, flat: pvs_run_flow(mandel, x, y, t, flat, [0] * 8, None)))}\n"
    gcdp = [(0x40, 20, 0, 1, 0), (0x13, 20, 20, IMM, 255), (0x10, 20, 20, IMM, 1), (0x40, 21, 1, 0, 1),
            (0x17, 21, 21, IMM, 8), (0x13, 21, 21, IMM, 255), (0x10, 21, 21, IMM, 1), (0x65, 0, 0, 0, 600),
            (0x1F, 22, 20, 21, 0), (0x66, 0, 22, 0, 0), (0x1E, 23, 20, 21, 0), (0x62, 0, 23, 0, 0),
            (0x11, 21, 21, 20, 0), (0x63, 0, 0, 0, 0), (0x11, 20, 20, 21, 0), (0x64, 0, 0, 0, 0),
            (0x10, 24, 24, IMM, 1), (0x67, 0, 0, 0, 0), (0x16, 24, 24, IMM, 8), (0x14, 20, 20, 24, 0), (0x50, 0, 20, 0, 0)]
    def pvs_tex(slot, x, y):  # TEX: coordinates modulo the size
        s = (ta, tb)[slot]
        return s.px[(y % s.h) * s.w + x % s.w]
    out += f"PVS pgcd (IF / ELSE dans LOOP) : {fnv(image(lambda x, y, t, flat: pvs_run_flow(gcdp, x, y, t, flat, [0] * 8, pvs_tex)))}\n"
    out += "chargement RDNA 2 : 0\n"

    # 2. RDNA 2 shaders: what their LLVM IR source (tests/rdna/*.ll) computes.
    def s32(v):
        v &= M32
        return v - (1 << 32) if v & 0x80000000 else v
    def pattern(x, y, t, flat):
        v = (((x * 37) ^ (y * 91)) & M32) >> 3
        return (v & 0x00F0F0F0) ^ (t << 20) ^ flat
    out += f"RDNA pattern : {fnv(image(pattern))}\n"
    def branches(x, y, t, flat):
        if ((x ^ y) & 8) == 0:
            res = s32((((x * 0x9E3779B1) & M32) >> 3) | flat)
        else:
            res = s32(0x12345678 - ((y // 3) << t)) >> 2
        r2 = res & M32 if res > 0x01000000 else 0xDEADBEEF
        return (r2 + 77) & M32 if x < 41 else r2
    out += f"RDNA branches : {fnv(image(branches))}\n"
    def mandel_int(x, y, t, flat):
        cr, ci = s32(x * 128 - 9011), s32(y * 128 - 4096)
        zr = zi = n = 0
        while True:
            zr2, zi2 = s32(zr * zr) >> 12, s32(zi * zi) >> 12
            if s32(zr2 + zi2) > 16384 or n >= 48:
                break
            zr, zi = s32(zr2 - zi2 + cr), s32((s32(zr * zi) >> 11) + ci)
            n += 1
        return (n * 197379) | 0xFF000000
    out += f"RDNA mandelbrot_int : {fnv(image(mandel_int))}\n"
    def mandel_float(sx, ox, sy, oy, limit):
        def shader(x, y, t, flat):
            cr = f32(f32(float(x) * sx) + ox)
            ci = f32(f32(float(y) * sy) + oy)
            zr = zi = 0.0
            n = 0
            while True:
                zr2, zi2 = f32(zr * zr), f32(zi * zi)
                if f32(zr2 + zi2) > 4.0 or n >= limit:
                    break
                nzr = f32(f32(zr2 - zi2) + cr)
                p = f32(zr * zi)
                zi = f32(f32(p + p) + ci)
                zr = nzr
                n += 1
            return palette.px[n & 15]
        return shader
    out += f"RDNA mandelbrot_float : {fnv(image(mandel_float(f32(0.047), f32(-2.2), f32(0.0625), f32(-1.2), 40)))}\n"
    def gcd(x, y, t, flat):
        a = int(f32(unorm(ta, x, y, 0) * 255.0)) + 1
        b = int(f32(unorm(tb, y, x, 1) * 255.0)) + 1
        n = 0
        while a != b:
            if a < b:
                b -= a
            else:
                a -= b
            n += 1
        return a | (n << 8)
    out += f"RDNA gcd : {fnv(image(gcd))}\n"
    def blur(x, y, t, flat):
        acc = [0.0] * 4
        for dy in range(-2, 3):
            for dx in range(-2, 3):
                sx, sy = min(max(x + dx, 0), 28), min(max(y + dy, 0), 16)
                for c in range(4):
                    acc[c] = f32(acc[c] + unorm(ta, sx, sy, c))
        inv = f32(1.0 / 25.0)
        return outf([f32(a * inv) for a in acc])
    out += f"RDNA blur : {fnv(image(blur))}\n"
    out += "RDNA shading (non relu) : 0\n"

    # 3. Animation: 24 frames of the float Mandelbrot, zooming in.
    scale = f32(0.047)
    frames = bytearray()
    for _ in range(24):
        half_w, half_h = f32(32.0 * scale), f32(24.0 * scale)
        ox, oy = f32(f32(-0.7436) - half_w), f32(f32(0.1318) - half_h)
        frames += image(mandel_float(scale, ox, scale, oy, 40))
        scale = f32(scale * f32(0.85))
    out += f"images presentees : 24\nanimation (24 images 64x48) : {fnv(frames)}\n"
    out += "instruction hors du sous-ensemble : -22\nbranchement hors du programme : -22\noptions inconnues : -22\n"
    return out


def f32_round(q):
    """Fraction -> nearest float32 (ties to even), denormals included: the exact fused multiply-add."""
    if q == 0:
        return 0.0
    sign = -1.0 if q < 0 else 1.0
    q = abs(q)
    e = q.numerator.bit_length() - q.denominator.bit_length() - 24
    while q / Fraction(2) ** e >= 2 ** 24:
        e += 1
    while q / Fraction(2) ** e < 2 ** 23:
        e -= 1
    e = max(e, -149)
    m = q / Fraction(2) ** e
    n = m.numerator // m.denominator
    r = m - n
    if r > Fraction(1, 2) or (r == Fraction(1, 2) and n % 2 == 1):
        n += 1
    return sign * n * 2.0 ** e


def flush(x):
    """FLOAT_MODE 0 of f32 (attribute denormal-fp-math-f32 preserve-sign): denormals -> 0 of the same sign (a NaN
    stays a NaN)."""
    return x if x != x or x == 0 or abs(x) >= 2.0 ** -126 else math.copysign(0.0, x)


def compute():
    """The x86-64 program compute (v0.11), from the LLVM IR sources of tests/rdna/cs_*.ll."""
    st = [0x5EED0C0DE11]
    def nxt():
        st[0] = (st[0] * 6364136223846793005 + 1442695040888963407) & M64
        return st[0] >> 33
    data = []
    for _ in range(4096):
        lo = nxt() & M32
        hi = (nxt() << 17) & M32
        data.append(lo ^ hi)
    heat = [f32(f32(float(nxt() % 20001) / 100.0) - 100.0) for _ in range(1024)]
    words = lambda w: fnv(struct.pack(f"<{len(w)}I", *w))
    out = "creation et chargement : 0\n"
    # cs_reduce: sum of the 64 words x k of each group.
    red = [sum(data[g * 64 + t] * 37 for t in range(64)) & M32 for g in range(64)]
    out += f"reduction (64 groupes x 64 mots) : {words(red)}\n"
    scan = []
    for g in range(32):
        s = 0
        for t in range(128):
            s = (s + data[g * 128 + t]) & M32
            scan.append(s)
    out += f"somme prefixe (32 groupes x 128 mots) : {words(scan)}\n"
    tr = [0] * 4096
    for y in range(64):
        for x in range(64):
            tr[x * 64 + y] = data[y * 64 + x]
    out += f"transposition 64 x 64 : {words(tr)}\n"
    hist = [0] * 256
    for w in data:
        for b in range(4):
            hist[(w >> (8 * b)) & 0xFF] += 1
    out += f"histogramme (256 classes) : {words(hist)}\n"
    out1, out2 = [0] * 3072, [0x55555555] * 768
    for g in range(24):
        v = data[g * 32:g * 32 + 32]
        scanw, s, mask = [], 0, 0
        for l in range(32):
            s = (s + v[l]) & M32
            scanw.append(s)
            mask |= (v[l] & 1) << l
        total, count = scanw[31], bin(mask).count("1")
        for l in range(32):
            rank = bin(mask & ((1 << l) - 1)).count("1")
            mirror = v[(l & 16) + 15 - (l & 15)]
            x2 = v[l ^ 16] ^ mirror ^ v[0]
            out1[(g * 32 + l) * 4:(g * 32 + l) * 4 + 4] = [scanw[l], rank | count << 16, (v[l ^ 16] + v[31 - l]) & M32,
                                                           total if l == 5 else x2]
            if v[l] & 1:
                out2[g * 32 + rank] = v[l]
    out += f"operations de vague (24 x 32 voies) : {words(out1)}\n"
    out += f"valeurs impaires tassees : {words(out2)}\n"
    k = f32(0.2)
    u = heat[:]
    for _ in range(40):
        v = u[:]
        for i in range(1, 1023):
            a, c, ui = flush(u[i - 1]), flush(u[i + 1]), flush(u[i])
            u2 = flush(f32(ui * 2.0))
            ac = flush(f32(a + c))
            lap = flush(f32(ac - u2))
            v[i] = flush(f32_round(Fraction(k) * Fraction(lap) + Fraction(ui)))
        u = v
    out += f"chaleur (40 pas, 1024 flottants) : {fnv(struct.pack('<1024f', *u))}\n"
    out += ("operations entre voies dans un groupe de 2 vagues : -22\ngroupe de 2048 fils : -22\n"
            "shader de calcul charge comme shader de pixels : -22\nshader de calcul dessine : -22\n")
    return out


# --- clipping of the graphics pipeline (v0.14), shared by graphics and scene3d ---
def clip_polygon(poly, guard):
    """[(pos (4 float32), weights (3 doubles))] -> (polygon, clipped): [] when the three vertices are outside
    one plane of the view volume, or fewer than 3 vertices remain. v0.14 (docs/gpu-rdna.md section 12):
    Sutherland-Hodgman against z, w - z, then x and y against 2w (guard band: no depth surface, one target)
    or w. Distances in double (Python floats), from the float32 coordinates."""
    def dist(v, plane, g):
        x, y, z, w = v[0]
        gw = 2.0 * w if g else w
        return (z, w - z, gw - x, x + gw, gw - y, y + gw)[plane]
    for plane in range(6):
        if all(dist(v, plane, False) < 0.0 for v in poly):
            return [], False
    clipped = False
    for plane in range(6):
        if all(dist(v, plane, guard) >= 0.0 for v in poly):
            continue
        clipped = True
        out = []
        for k in range(len(poly)):
            cur, nx = poly[k], poly[(k + 1) % len(poly)]
            dc, dn = dist(cur, plane, guard), dist(nx, plane, guard)
            if dc >= 0.0:
                out.append(cur)
            if (dc >= 0.0) != (dn >= 0.0):
                vin, vout = (cur, nx) if dc >= 0.0 else (nx, cur)
                di, do = dist(vin, plane, guard), dist(vout, plane, guard)
                t = di / (di - do)
                pos = [f32(vin[0][c] + t * (vout[0][c] - vin[0][c])) for c in range(4)]
                wts = [vin[1][c] + t * (vout[1][c] - vin[1][c]) for c in range(3)]
                out.append((pos, wts))
        if len(out) < 3:
            return [], True
        poly = out
    return poly, clipped


# --- graphics (v0.12): the RDNA 2 graphics pipeline, from docs/gpu-rdna.md and the LLVM IR sources ---
def raster_weights(a, b, c, width, height, one):
    """Pixels covered by triangle a, b, c (coordinates in 1/one pixel, centre of pixel x at one * x + one / 2,
    top-left rule) with the barycentric weights (la, lb, lc) of a, b, c in the given order (doubles)."""
    def edge(p, q, x, y):
        return (q[0] - p[0]) * (y - p[1]) - (q[1] - p[1]) * (x - p[0])
    area = edge(a, b, c[0], c[1])
    if area == 0:
        return
    oa, ob, oc = (a, b, c) if area > 0 else (a, c, b)  # interior on the positive side of each edge
    def owned(p, q):
        dy, dx = q[1] - p[1], q[0] - p[0]
        return dy < 0 or (dy == 0 and dx > 0)
    edges = [(ob, oc), (oc, oa), (oa, ob)]
    half = one // 2
    xs, ys = [a[0], b[0], c[0]], [a[1], b[1], c[1]]
    x0 = max(0, -((half - min(xs)) // one))
    x1 = min(width - 1, (max(xs) - half) // one)
    y0 = max(0, -((half - min(ys)) // one))
    y1 = min(height - 1, (max(ys) - half) // one)
    for py in range(y0, y1 + 1):
        cy = one * py + half
        for px in range(x0, x1 + 1):
            cx = one * px + half
            if any(edge(p, q, cx, cy) < 0 or (edge(p, q, cx, cy) == 0 and not owned(p, q)) for p, q in edges):
                continue
            # int / int: correctly rounded double, like double(w) / double(area) (|w| < 2^53).
            yield px, py, edge(b, c, cx, cy) / area, edge(c, a, cx, cy) / area, edge(a, b, cx, cy) / area


def graphics():
    """The x86-64 program graphics (v0.12): vertex shaders tests/rdna/gfx_vs_*.ll, pixel shaders gfx_ps_*.ll,
    fixed functions of docs/gpu-rdna.md (viewport, 8 subpixel bits, barycentrics, v_interp_*)."""
    st = [0x6A11E2C0FFEE]
    def nxt():
        st[0] = (st[0] * 6364136223846793005 + 1442695040888963407) & M64
        return st[0] >> 33
    W, H, T = 64, 48, 20
    texture = [nxt() & M32 for _ in range(256)]
    vb = []
    for _ in range(3 * T):
        xs = float(nxt() % (96 * 16) - 16 * 16) / 16.0
        ys = float(nxt() % (72 * 16) - 12 * 16) / 16.0
        v = [f32(f32(xs / 32.0) - 1.0), f32(f32(ys / 24.0) - 1.0), 0.5, 1.0]
        v += [f32(float(nxt() % 256) / 255.0) for _ in range(4)]
        v += [float(nxt() % 1024) / 1024.0, float(nxt() % 1024) / 1024.0, 0.0, 0.0]
        vb.append(v)
    K255 = struct.unpack(">d", bytes.fromhex("3F70101020000000"))[0]  # the float constant of gfx_ps_bits.ll

    def fl(x):  # float mode 0x00: f32 denormals flushed
        return flush(f32(x))
    def fma(a, b, c):
        return flush(f32_round(Fraction(a) * Fraction(b) + Fraction(c)))

    def vs_basic(v, matrix):  # gfx_vs_basic.ll: pos0 = position, param0 = colour, param1 = (u, v, 0, 1)
        return v[0:4], [v[4:8], [v[8], v[9], 0.0, 1.0]]
    def vs_transform(v, m):  # gfx_vs_transform.ll: pos0 = m x position (rows, fmul then fadd in order)
        x, y, z = v[0], v[1], v[2]
        pos = []
        for r in range(4):
            s = fl(fl(m[4 * r] * x) + fl(m[4 * r + 1] * y))
            s = fl(s + fl(m[4 * r + 2] * z))
            pos.append(fl(s + m[4 * r + 3]))
        return pos, [v[4:8], [v[8], v[9], 0.0, 1.0]]

    def interp(params, attr, chan, i, j):  # v_interp_p1 then v_interp_p2 (fused, P10 = p1 - p0)
        p0, p1, p2 = (params[k][attr][chan] for k in range(3))
        return fma(fl(p2 - p0), j, fma(fl(p1 - p0), i, p0))
    def texel(x, y, c):  # image_load of the 16 x 16 texture: 0 outside, unorm8 -> float
        word = texture[y * 16 + x] if 0 <= x < 16 and 0 <= y < 16 else 0
        return f32_round(Fraction((word >> (8 * c)) & 0xFF, 255))

    def ps_colour(f):
        return [interp(f["params"], 0, c, f["i"], f["j"]) for c in range(4)]
    def ps_texture(f):
        u = interp(f["params"], 1, 0, f["i"], f["j"])
        v = interp(f["params"], 1, 1, f["i"], f["j"])
        ui, vi = int(fl(u * 16.0)), int(fl(v * 16.0))  # fptosi: truncation
        tex = [texel(ui, vi, c) for c in range(4)]
        col = [interp(f["params"], 0, c, f["i"], f["j"]) for c in range(3)]
        return [fl(tex[c] * col[c]) for c in range(3)] + [tex[3]]
    def ps_checker(f):
        col = [interp(f["params"], 0, c, f["li"], f["lj"]) for c in range(3)]
        xi, yi = int(f["x"] + 0.5), int(f["y"] + 0.5)  # POS_X_FLOAT / POS_Y_FLOAT: centre of the pixel
        if ((xi >> 3) ^ (yi >> 3)) & 1:
            col = [fl(1.0 - c) for c in col]
        return col + [1.0]
    def ps_bits(f):
        bits = struct.unpack("<I", struct.pack("<f", interp(f["params"], 1, 0, f["i"], f["j"])))[0]
        return [fl(float((bits >> (8 * k)) & 0xFF) * K255) for k in range(4)]

    def render(vs, ps, matrix=None):
        px = [0xFF000000] * (W * H)
        outs = [vs(v, matrix) for v in vb]
        for t in range(0, 3 * T, 3):
            tri = outs[t:t + 3]
            # v0.14: clipped like every draw (DRAW_RDNA: no depth surface, one target, so the guard band).
            poly, _ = clip_polygon([(tri[k][0], [1.0 if c == k else 0.0 for c in range(3)]) for k in range(3)], True)
            params = [p for _, p in tri]
            for f in range(1, len(poly) - 1):
                sub = [poly[0], poly[f], poly[f + 1]]
                screen, ws = [], []
                for pos, _ in sub:
                    x, y, z, w = pos
                    if not (w > 0.0):
                        break
                    fx = f32(f32(32.0 * f32(x / w)) + 32.0)
                    fy = f32(f32(24.0 * f32(y / w)) + 24.0)
                    sx, sy = round(fx * 256.0), round(fy * 256.0)  # round(): halves to even
                    if abs(sx) >= 8192 * 256 or abs(sy) >= 8192 * 256:
                        break
                    screen.append((sx, sy))
                    ws.append(w)
                if len(screen) < 3:
                    continue
                def compose(c, corner):  # weights of the sub-triangle -> of the drawn triangle
                    return c[0] * sub[0][1][corner] + c[1] * sub[1][1][corner] + c[2] * sub[2][1][corner]
                for x, y, la, lb, lc in raster_weights(screen[0], screen[1], screen[2], W, H, 256):
                    qa, qb, qc = la / ws[0], lb / ws[1], lc / ws[2]
                    total = qa + qb + qc
                    beta = (qa / total, qb / total, qc / total)
                    frag = {"i": f32(compose(beta, 1)), "j": f32(compose(beta, 2)), "li": f32(compose((la, lb, lc), 1)),
                            "lj": f32(compose((la, lb, lc), 2)), "x": x, "y": y, "params": params}
                    px[y * W + x] = outf(ps(frag))
        return fnv(b"".join(v.to_bytes(4, "little") for v in px))

    out = "chargement : 0\n"
    out += f"couleur interpolee : {render(vs_basic, ps_colour)}\n"
    out += f"texture x couleur : {render(vs_basic, ps_texture)}\n"
    out += f"damier (interpolation lineaire, position) : {render(vs_basic, ps_checker)}\n"
    for v in vb:
        w = 0.5 * 2.0 ** (nxt() % 4)
        v[0:4] = [c * w for c in v[0:4]]
    out += f"bits de l'interpolation (perspective) : {render(vs_basic, ps_bits)}\n"
    for v in vb:
        v[0] = f32(float(nxt() % 2001 - 1000) / 1000.0)
        v[1] = f32(float(nxt() % 1201 - 600) / 1000.0)
        v[2], v[3] = 0.0, 1.0
    frames = b""
    for frame in range(5):
        a = 0.25 * (frame + 1)
        m = [f32(0.9), 0.0, 0.0, f32(0.05), 0.0, f32(0.9), 0.0, f32(0.1), 0.0, 0.5 * a, 0.0, 0.5, 0.0, a, 0.0, 1.0]
        frames += render(vs_transform, ps_texture if frame % 2 else ps_colour, m).to_bytes(8, "little")
    out += f"perspective libre (5 images) : {fnv(frames)}\n"
    out += ("4 sommets (pas un multiple de 3) : -22\nshader de pixels comme shader de sommets : -22\n"
            "entree PERSP_SAMPLE : -22\ninterpolation dans un shader de sommets : -22\n")
    return out


# --- scene3d (v0.13, clipping of v0.14): view volume, guard band, near and far planes; indices, depth, blending ---
CLIP3D = {}


def scene3d():
    """The x86-64 program scene3d (v0.13): gfx_vs_transform.ll and gfx_ps_colour.ll, the fixed functions of
    docs/gpu-rdna.md sections 11 and 12 (rejection, Sutherland-Hodgman clipping against z >= 0, w - z >= 0 and
    the guard band or the view volume, fan, depth z / w interpolated without perspective, comparison, blending
    on the bytes). Fills CLIP3D with the counts."""
    st = [0x3D5CE7E0B1A5]
    def nxt():
        st[0] = (st[0] * 6364136223846793005 + 1442695040888963407) & M64
        return st[0] >> 33
    W, H, GRID, EXTRA, CLEAR_T = 64, 48, 7, 16, 8
    N_EXTRA, N_GRID = 3 * EXTRA, GRID * GRID

    def fl(x):  # float mode 0x00: f32 denormals flushed
        return flush(f32(x))
    def fma(a, b, c):
        return flush(f32_round(Fraction(a) * Fraction(b) + Fraction(c)))
    def milli(v):
        return f32(float(v) / 1000.0)

    pool = []
    def vertex(x, y, z, alpha255):
        v = [milli(x), milli(y), milli(z), 1.0]
        v += [f32(float(nxt() % 256) / 255.0) for _ in range(3)]
        v.append(f32(float(alpha255) / 255.0))
        v += [float(nxt() % 1024) / 1024.0, float(nxt() % 1024) / 1024.0, 0.0, 0.0]
        pool.append(v)
    def triangle(z_min, z_range, alpha255):
        cx, cy = nxt() % 4001 - 2000, nxt() % 2401 - 1200
        cz = z_min + nxt() % (z_range + 1)
        for _ in range(3):
            x = cx + nxt() % 1601 - 800
            y = cy + nxt() % 1201 - 600
            z = max(200, cz + nxt() % 2001 - 1000)
            vertex(x, y, z, alpha255)
    for _ in range(EXTRA):
        triangle(300, 9200, 255)
    for j in range(GRID):
        for i in range(GRID):
            vertex(1000 * i - 3000, 700 + nxt() % 500, 400 + 1600 * j, 255)
    for _ in range(CLEAR_T):
        alpha = 51 + nxt() % 154
        triangle(1500, 5500, alpha)
    opaque = list(range(N_EXTRA))
    for j in range(GRID - 1):
        for i in range(GRID - 1):
            v00 = N_EXTRA + j * GRID + i
            v10, v01 = v00 + 1, v00 + GRID
            opaque += [v00, v10, v01 + 1, v00, v01 + 1, v01]
    clear = list(range(N_EXTRA + N_GRID, N_EXTRA + N_GRID + 3 * CLEAR_T))

    def vs_transform(v, m):  # gfx_vs_transform.ll: pos0 = m x position (rows, fmul then fadd in order)
        pos = []
        for r in range(4):
            acc = fl(fl(m[4 * r] * v[0]) + fl(m[4 * r + 1] * v[1]))
            acc = fl(acc + fl(m[4 * r + 2] * v[2]))
            pos.append(fl(acc + m[4 * r + 3]))
        return pos, [v[4:8], [v[8], v[9], 0.0, 1.0]]
    def interp(params, attr, chan, i, j):  # v_interp_p1 then v_interp_p2 (fused, P10 = p1 - p0)
        p0, p1, p2 = (params[k][attr][chan] for k in range(3))
        return fma(fl(p2 - p0), j, fma(fl(p1 - p0), i, p0))

    def nearest255(n):  # nearest integer to n / 255 (never halfway)
        q, r = divmod(n, 255)
        return q + (1 if 2 * r > 255 else 0)
    def blend(src, dst):
        a = src >> 24
        out = 0
        for c in range(3):
            sc, dc = (src >> (8 * c)) & 0xFF, (dst >> (8 * c)) & 0xFF
            out |= nearest255(sc * a + dc * (255 - a)) << (8 * c)
        return out | nearest255(255 * a + (dst >> 24) * (255 - a)) << 24
    def passes(op, frag, stored):
        return [False, frag < stored, frag == stored, frag <= stored, frag > stored, frag != stored, frag >= stored, True][op]

    counts = {"triangles": 0, "inside": 0, "clipped": 0, "produced": 0, "rejected": 0, "dropped": 0}
    def draw(colour, depth, ids, m, test, write, op, use_blend):
        outs = {}
        for t in range(0, len(ids), 3):
            counts["triangles"] += 1
            tri = []
            for k in range(3):
                if ids[t + k] not in outs:
                    outs[ids[t + k]] = vs_transform(pool[ids[t + k]], m)
                tri.append(outs[ids[t + k]])
            poly = [(tri[k][0], [1.0 if c == k else 0.0 for c in range(3)]) for k in range(3)]
            poly, clipped = clip_polygon(poly, not test)  # depth surface bound iff the test is on
            if not poly:
                counts["rejected"] += 1
                continue
            if clipped:
                counts["clipped"] += 1
                counts["produced"] += len(poly) - 2
            else:
                counts["inside"] += 1
            params = [p for _, p in tri]
            for f in range(1, len(poly) - 1):
                sub = [poly[0], poly[f], poly[f + 1]]
                screen, ws, zn = [], [], []
                for pos, _ in sub:
                    x, y, z, w = pos
                    fx = f32(f32(32.0 * f32(x / w)) + 32.0)
                    fy = f32(f32(24.0 * f32(y / w)) + 24.0)
                    sx, sy = round(fx * 256.0), round(fy * 256.0)  # round(): halves to even
                    if not (w > 0.0) or abs(sx) >= 8192 * 256 or abs(sy) >= 8192 * 256:
                        break
                    screen.append((sx, sy))
                    ws.append(w)
                    zn.append(f32(z / w))
                if len(screen) < 3:
                    counts["dropped"] += 1
                    continue
                for x, y, la, lb, lc in raster_weights(screen[0], screen[1], screen[2], W, H, 256):
                    zf = min(max(f32(la * zn[0] + lb * zn[1] + lc * zn[2]), 0.0), 1.0)
                    at = y * W + x
                    if test and not passes(op, zf, depth[at]):
                        continue
                    qa, qb, qc = la / ws[0], lb / ws[1], lc / ws[2]
                    total = qa + qb + qc
                    beta = (qa / total, qb / total, qc / total)
                    i = f32(beta[0] * sub[0][1][1] + beta[1] * sub[1][1][1] + beta[2] * sub[2][1][1])
                    j = f32(beta[0] * sub[0][1][2] + beta[1] * sub[1][1][2] + beta[2] * sub[2][1][2])
                    c = outf([interp(params, 0, ch, i, j) for ch in range(4)])  # gfx_ps_colour.ll
                    colour[at] = blend(c, colour[at]) if use_blend else c
                    if test and write:
                        depth[at] = zf

    def matrix(cam):
        a, c, z = f32(8.0 / 7.0), f32(-8.0 / 7.0), milli(cam)
        m = [0.0] * 16
        m[0], m[5], m[10], m[11], m[14], m[15] = f32(1.2), f32(1.6), a, f32(c - f32(a * z)), 1.0, -z
        return m
    def fbytes(values):
        return b"".join(struct.pack("<f", v) for v in values)
    def words(values):
        return b"".join(v.to_bytes(4, "little") for v in values)

    hashes = b""
    for cam in (0, 1500, -1000):
        m = matrix(cam)
        colour, depth = [0xFF302010] * (W * H), [1.0] * (W * H)
        draw(colour, depth, opaque, m, True, True, 1, False)
        draw(colour, depth, clear, m, True, False, 3, True)
        hashes += fnv(words(colour)).to_bytes(8, "little") + fnv(fbytes(depth)).to_bytes(8, "little")
    out = "chargement : 0\n"
    out += f"images (couleur, profondeur ; 3 cameras) : {fnv(hashes)}\n"
    colour = [0xFF000000] * (W * H)
    draw(colour, [1.0] * (W * H), list(range(N_EXTRA)), matrix(0), False, False, 0, False)
    out += f"DRAW_RDNA sans profondeur (decoupe) : {fnv(words(colour))}\n"
    out += ("profondeur d'une autre taille : -22\nsurface de profondeur sans test : -22\n"
            "test sans surface de profondeur : -22\nindices 32 bits non alignes : -22\n"
            "indices au-dela de la surface : -22\netat inconnu : -22\n")
    CLIP3D.update(counts)
    return out


# --- gbuffer (v0.14): several targets, depth written by the shader, face culling, guard band ---
CLIPMRT = {}


def gbuffer():
    """The x86-64 program gbuffer (v0.14): parallelepipeds with integer half-edges drawn with DRAW_RDNA_MRT, from the
    LLVM IR sources (gfx_vs_transform, gfx_ps_gbuffer, gfx_ps_mrt8, gfx_ps_colour) and docs/gpu-rdna.md section 12:
    rejection and clipping (guard band without depth surface and with one target), facing from the float pixel
    coordinates (det = ex fy - ey fx, counter-clockwise when det < 0, zero area: back), culling, every bound target
    given its export, the depth test after the shader when it exports mrtz. Fills CLIPMRT with the counts."""
    st = [0x6B0FFE12C0BE]
    def nxt():
        st[0] = (st[0] * 6364136223846793005 + 1442695040888963407) & M64
        return st[0] >> 33
    W, H, BOXES = 64, 48, 12

    def fl(x):  # float mode 0x00: f32 denormals flushed
        return flush(f32(x))
    def fma(a, b, c):
        return flush(f32_round(Fraction(a) * Fraction(b) + Fraction(c)))
    def milli(v):
        return f32(float(v) / 1000.0)
    def cdiv(a, b):  # C division of integers (toward zero)
        q = abs(a) // abs(b)
        return q if (a >= 0) == (b >= 0) else -q

    pool = []
    for c in range(BOXES):
        big = c % 4 == 0
        h = 1500 + nxt() % 1501 if big else 300 + nxt() % 701
        cx, cy = nxt() % 8001 - 4000, nxt() % 6001 - 3000
        cz = 600 + nxt() % 1801 if big else 1200 + nxt() % 8001
        e = [[h if a == k else nxt() % (2 * cdiv(h, 3) + 1) - cdiv(h, 3) for k in range(3)] for a in range(3)]
        alpha = 0.5 if c % 3 == 1 else 1.0  # the same at the 8 corners (gfx_ps_gbuffer: NaN depth below 0.75)
        for i in range(8):
            sx, sy, sz = (1 if i & 1 else -1), (1 if i & 2 else -1), (1 if i & 4 else -1)
            v = [milli(cx + sx * e[0][0] + sy * e[1][0] + sz * e[2][0]), milli(cy + sx * e[0][1] + sy * e[1][1] + sz * e[2][1]),
                 milli(cz + sx * e[0][2] + sy * e[1][2] + sz * e[2][2]), 1.0]
            v += [f32(float(nxt() % 256) / 255.0) for _ in range(3)] + [alpha]
            v += [float(nxt() % 1024) / 1024.0, float(nxt() % 1024) / 1024.0, 0.0, 0.0]
            pool.append(v)
    faces = [(0, 4, 6, 2), (1, 3, 7, 5), (0, 1, 5, 4), (2, 6, 7, 3), (0, 2, 3, 1), (4, 5, 7, 6)]
    ids = [8 * c + q[k] for c in range(BOXES) for q in faces for k in (0, 1, 2, 0, 2, 3)]
    a, cc = f32(8.0 / 7.0), f32(-8.0 / 7.0)
    m = [0.0] * 16
    m[0], m[5], m[10], m[11], m[14] = f32(1.2), f32(1.6), a, cc, 1.0

    def vs_transform(v):  # gfx_vs_transform.ll: pos0 = m x position (rows, fmul then fadd in order)
        pos = []
        for r in range(4):
            acc = fl(fl(m[4 * r] * v[0]) + fl(m[4 * r + 1] * v[1]))
            acc = fl(acc + fl(m[4 * r + 2] * v[2]))
            pos.append(fl(acc + m[4 * r + 3]))
        return pos, [v[4:8], [v[8], v[9], 0.0, 1.0]]
    outs = [vs_transform(v) for v in pool]
    def interp(params, attr, chan, i, j):  # v_interp_p1 then v_interp_p2 (fused, P10 = p1 - p0)
        p0, p1, p2 = (params[k][attr][chan] for k in range(3))
        return fma(fl(p2 - p0), j, fma(fl(p1 - p0), i, p0))

    def ps_exports(name, params, i, j):
        """{target: packed colour}, depth or None (the LLVM IR sources)."""
        col = [interp(params, 0, ch, i, j) for ch in range(4)]
        if name == "gbuffer":
            u, v = interp(params, 1, 0, i, j), interp(params, 1, 1, i, j)
            inv = [fl(1.0 - x) for x in col[:3]]
            z = float("nan") if col[3] < 0.75 else fl(fl(u * 1.5) - 0.25)  # mrtz: 1.5 u - 0.25, NaN where alpha < 0.75
            return {0: outf(col), 1: outf([u, v, 0.0, 1.0]), 2: outf(inv + [col[3]])}, z
        if name == "mrt8":
            neg = [fl(1.0 - x) for x in col]
            out = {}
            for k in range(8):
                src, r = (col if k < 4 else neg), k % 4
                out[k] = outf([src[(r + q) % 4] for q in range(4)])
            return out, None
        return {0: outf(col)}, None  # gfx_ps_colour

    counts = {"triangles": 0, "inside": 0, "clipped": 0, "produced": 0, "rejected": 0, "dropped": 0, "culled": 0}
    def draw(targets, depth, ps, test, write, op, cull_front, cull_back, clockwise):
        """targets: {k: list of packed colours}; depth: list of floats or None."""
        guard = depth is None and len(targets) == 1
        for t in range(0, len(ids), 3):
            counts["triangles"] += 1
            tri = [outs[ids[t + k]] for k in range(3)]
            poly, clipped = clip_polygon([(tri[k][0], [1.0 if c == k else 0.0 for c in range(3)]) for k in range(3)], guard)
            if not poly:
                counts["rejected"] += 1
                continue
            if clipped:
                counts["clipped"] += 1
                counts["produced"] += len(poly) - 2
            else:
                counts["inside"] += 1
            params = [p for _, p in tri]
            for f in range(1, len(poly) - 1):
                sub = [poly[0], poly[f], poly[f + 1]]
                screen, ws, zn, fxy = [], [], [], []
                for pos, _ in sub:
                    x, y, z, w = pos
                    fx = f32(f32(32.0 * f32(x / w)) + 32.0)
                    fy = f32(f32(24.0 * f32(y / w)) + 24.0)
                    sx, sy = round(fx * 256.0), round(fy * 256.0)  # round(): halves to even
                    if not (w > 0.0) or abs(sx) >= 8192 * 256 or abs(sy) >= 8192 * 256:
                        break
                    screen.append((sx, sy))
                    ws.append(w)
                    zn.append(f32(z / w))
                    fxy.append((fx, fy))
                if len(screen) < 3:
                    counts["dropped"] += 1
                    continue
                if cull_front or cull_back:  # facing in float32 (fixed function: denormals kept)
                    ex, ey = f32(fxy[0][0] - fxy[2][0]), f32(fxy[0][1] - fxy[2][1])
                    gx, gy = f32(fxy[1][0] - fxy[2][0]), f32(fxy[1][1] - fxy[2][1])
                    det = f32(f32(ex * gy) - f32(ey * gx))
                    front = det > 0.0 if clockwise else det < 0.0
                    if (cull_front if front else cull_back):
                        counts["culled"] += 1
                        continue
                def compose(cf, corner):
                    return cf[0] * sub[0][1][corner] + cf[1] * sub[1][1][corner] + cf[2] * sub[2][1][corner]
                for x, y, la, lb, lc in raster_weights(screen[0], screen[1], screen[2], W, H, 256):
                    zf = min(max(f32(la * zn[0] + lb * zn[1] + lc * zn[2]), 0.0), 1.0)
                    at = y * W + x
                    late = ps == "gbuffer"
                    if test and not late and not passes(op, zf, depth[at]):
                        continue
                    qa, qb, qc = la / ws[0], lb / ws[1], lc / ws[2]
                    total = qa + qb + qc
                    beta = (qa / total, qb / total, qc / total)
                    exports, zs = ps_exports(ps, params, f32(compose(beta, 1)), f32(compose(beta, 2)))
                    if zs is not None:
                        zf = 0.0 if zs != zs else min(max(zs, 0.0), 1.0)
                    if test and late and not passes(op, zf, depth[at]):
                        continue
                    for k, surface in targets.items():
                        surface[at] = exports.get(k, 0)
                    if test and write:
                        depth[at] = zf
    def passes(op, frag, stored):
        return [False, frag < stored, frag == stored, frag <= stored, frag > stored, frag != stored, frag >= stored, True][op]

    def scene(label, bound, ps, use_depth, cull_front=False, cull_back=False, clockwise=False):
        targets = {k: [0xFF302010] * (W * H) for k in bound}
        depth = [1.0] * (W * H) if use_depth else None
        draw(targets, depth, ps, use_depth, use_depth, 1, cull_front, cull_back, clockwise)
        data = b"".join(b"".join(v.to_bytes(4, "little") for v in targets[k]) for k in sorted(targets))
        if depth is not None:
            data += b"".join(struct.pack("<f", v) for v in depth)
        return f"{label} : {fnv(data)}\n"

    out = "chargement : 0\n"
    out += scene("G-buffer (3 cibles et mrtz, faces arriere eliminees)", (0, 1, 2), "gbuffer", True, cull_back=True)
    out += scene("8 cibles (profondeur, faces arriere eliminees)", range(8), "mrt8", True, cull_back=True)
    out += scene("une cible sans profondeur, faces arriere eliminees", (0,), "colour", False, cull_back=True)
    out += scene("une cible sans profondeur, faces avant horaires eliminees", (0,), "colour", False, cull_front=True, clockwise=True)
    out += scene("G-buffer sans mrt2 ni elimination", (0, 1), "gbuffer", True)
    out += ("cible non exportee : -22\nmeme surface pour deux cibles : -22\ncibles de tailles differentes : -22\n"
            "aucune cible : -22\netat inconnu : -22\n")
    CLIPMRT.update(counts)
    return out


# --- sampling (v0.15): image_sample, image_sample_l, image_sample_lz with the project's sampler ---
def f32s(x):
    """f32 with the overflow of float32 arithmetic: a result beyond the largest float32 rounds to infinity."""
    try:
        return f32(x)
    except OverflowError:
        return math.copysign(math.inf, x)


UNORM8 = [f32_round(Fraction(v, 255)) for v in range(256)]  # byte / 255 rounded to float32


def sample(tex, tw, th, state, s, t):
    """The project's sampler (docs/gpu-rdna.md section 13): u = s tw, v = t th in float32 (not finite -> 0, kept in
    [-2^30, 2^30]); nearest: texel (floor u, floor v); bilinear: the four texels around (u - 0.5, v - 0.5) weighted
    (1 - a)(1 - b), a (1 - b), (1 - a) b, a b, the products added in that order; addressing per coordinate:
    0 repeat, 1 clamp to edge, 2 mirrored repeat; channels byte / 255 (image_load). No denormal flushing (fixed
    function)."""
    def in_texels(c, n):
        x = f32s(c * n)
        if x != x or math.isinf(x):
            return 0.0
        return min(max(x, -2.0 ** 30), 2.0 ** 30)
    def addr(i, n, mode):
        if mode == 0:
            return i % n  # Python: non-negative remainder
        if mode == 2:
            p = i % (2 * n)
            return p if p < n else 2 * n - 1 - p
        return min(max(i, 0), n - 1)
    def texel(x, y):
        word = tex[addr(y, th, (state >> 3) & 3) * tw + addr(x, tw, (state >> 1) & 3)]
        return [UNORM8[(word >> (8 * c)) & 0xFF] for c in range(4)]
    uu, vv = in_texels(s, tw), in_texels(t, th)
    if not state & 1:
        return texel(math.floor(uu), math.floor(vv))
    a, b = f32(uu - 0.5), f32(vv - 0.5)
    x0, y0 = math.floor(a), math.floor(b)
    al, be = f32(a - x0), f32(b - y0)
    w = [f32(f32(1.0 - al) * f32(1.0 - be)), f32(al * f32(1.0 - be)), f32(f32(1.0 - al) * be), f32(al * be)]
    q = [texel(x0, y0), texel(x0 + 1, y0), texel(x0, y0 + 1), texel(x0 + 1, y0 + 1)]
    out = []
    for c in range(4):
        acc = f32(w[0] * q[0][c])
        for n in range(1, 4):
            acc = f32(acc + f32(w[n] * q[n][c]))
        out.append(acc)
    return out


def sampling():
    """The x86-64 program sampling (v0.15): gfx_ps_sample (s = (x + 0.5) c0 + c1, t = (y + 0.5) c2 + c3, mrt0 = the
    sample) on a square covering the target for the 18 states and 5 sets of coordinates, gfx_ps_sample_uv
    (image_sample_l and image_sample_lz of two textures, interpolated coordinates) on triangles in perspective,
    from the LLVM IR sources and docs/gpu-rdna.md sections 11 to 13."""
    st = [0x5A3B1E5EED15]
    def nxt():
        st[0] = (st[0] * 6364136223846793005 + 1442695040888963407) & M64
        return st[0] >> 33
    W, H, N = 64, 48, 60
    tex0 = [nxt() & M32 for _ in range(13 * 10)]
    tex1 = [nxt() & M32 for _ in range(16 * 8)]
    textures = {3: (tex0, 13, 10), 4: (tex1, 16, 8)}

    def fl(x):  # float mode 0x00: f32 denormals flushed, overflow to infinity
        return flush(f32s(x))
    def fma(a, b, c):
        return flush(f32_round(Fraction(a) * Fraction(b) + Fraction(c)))
    def vertex(x, y, w):
        v = [f32(x * w), f32(y * w), f32(0.5 * w), w]
        v += [f32_round(Fraction(nxt() % 256, 255)) for _ in range(4)]
        v += [float(nxt() % 1024) / 1024.0, float(nxt() % 1024) / 1024.0, 0.0, 0.0]
        return v
    def bits(u):
        return struct.unpack("<f", struct.pack("<I", u))[0]
    def image_hash(px):
        return fnv(b"".join(v.to_bytes(4, "little") for v in px))

    out = "chargement : 0\n"
    for _ in range(6):  # the square: gfx_ps_sample reads only the pixel position (every pixel drawn once)
        vertex(0.0, 0.0, 1.0)
    sets = [(3, 0x3D200000, 0xBF400000, 0x3D600000, 0xBF400000), (3, 0x3DE00000, 0xC0400000, 0x3E100000, 0xC0400000),
            (4, 0x3D800000, 0xBF080000, 0x3E000000, 0xBF100000), (3, 0x7E800000, 0x00000000, 0xFE800000, 0x00000000),
            (3, 0x3D200000, 0xBF400000, 0x00000000, 0x7FC00000)]
    for filt in range(2):
        hashes = b""
        for surface, *cb in sets:
            c = [bits(v) for v in cb]
            tex, tw, th = textures[surface]
            for au in range(3):
                for av in range(3):
                    state = filt | au << 1 | av << 3
                    px = []
                    for y in range(H):
                        for x in range(W):
                            s = fl(fl((x + 0.5) * c[0]) + c[1])
                            t = fl(fl((y + 0.5) * c[2]) + c[3])
                            px.append(outf(sample(tex, tw, th, state, s, t)))
                    hashes += image_hash(px).to_bytes(8, "little")
        label = "bilineaire" if filt else "plus proche"
        out += f"{label} (9 adressages x 5 jeux de coordonnees) : {fnv(hashes)}\n"

    vb = []
    for _ in range(N):
        xs = float(nxt() % (96 * 16) - 16 * 16) / 16.0
        ys = float(nxt() % (72 * 16) - 12 * 16) / 16.0
        w = 0.5 * 2.0 ** (nxt() % 4)
        vb.append(vertex(f32(f32(xs / 32.0) - 1.0), f32(f32(ys / 24.0) - 1.0), w))
    def interp(params, attr, chan, i, j):  # v_interp_p1 then v_interp_p2 (fused, P10 = p1 - p0)
        p0, p1, p2 = (params[k][attr][chan] for k in range(3))
        return fma(fl(p2 - p0), j, fma(fl(p1 - p0), i, p0))
    def ps_sample_uv(params, i, j, st1, st2):
        u, v = interp(params, 1, 0, i, j), interp(params, 1, 1, i, j)
        s = fl(fl(u * 3.0) + -1.0)
        t = fl(fl(v * 2.5) + -0.75)
        a = sample(tex0, 13, 10, st1, s, t)  # image_sample_l, LOD ignored (one level)
        b = sample(tex1, 16, 8, st2, t, s)   # image_sample_lz
        col = [interp(params, 0, ch, i, j) for ch in range(3)]
        return [fl(a[0] * col[0]), fl(a[1] * col[1]), fl(b[2] * col[2]), b[3]]
    pairs = [(1 | 2 << 1 | 0 << 3, 0 | 1 << 1 | 2 << 3), (0, 1 | 1 << 1 | 1 << 3), (1 | 0 << 1 | 2 << 3, 2 << 1 | 0 << 3)]
    hashes = b""
    for st1, st2 in pairs:
        px = [0xFF302010] * (W * H)
        for t0 in range(0, N, 3):
            tri = [(v[0:4], [v[4:8], [v[8], v[9], 0.0, 1.0]]) for v in vb[t0:t0 + 3]]  # gfx_vs_basic
            poly, _ = clip_polygon([(tri[k][0], [1.0 if c == k else 0.0 for c in range(3)]) for k in range(3)], True)
            params = [p for _, p in tri]
            for f in range(1, len(poly) - 1):
                sub = [poly[0], poly[f], poly[f + 1]]
                screen, ws = [], []
                for pos, _ in sub:
                    x, y, z, w = pos
                    fx = f32(f32(32.0 * f32(x / w)) + 32.0)
                    fy = f32(f32(24.0 * f32(y / w)) + 24.0)
                    screen.append((round(fx * 256.0), round(fy * 256.0)))
                    ws.append(w)
                def compose(cf, corner):
                    return cf[0] * sub[0][1][corner] + cf[1] * sub[1][1][corner] + cf[2] * sub[2][1][corner]
                for x, y, la, lb, lc in raster_weights(screen[0], screen[1], screen[2], W, H, 256):
                    qa, qb, qc = la / ws[0], lb / ws[1], lc / ws[2]
                    total = qa + qb + qc
                    beta = (qa / total, qb / total, qc / total)
                    px[y * W + x] = outf(ps_sample_uv(params, f32(compose(beta, 1)), f32(compose(beta, 2)), st1, st2))
        hashes += image_hash(px).to_bytes(8, "little")
    out += f"image_sample_l et image_sample_lz (perspective, 3 paires d'etats) : {fnv(hashes)}\n"
    out += ("adressage 3 : -22\nbits 31 a 18 : -22\nechantillonnage dans un shader de sommets : -22\n"
            "echantillonneur ecrit par le programme : -22\n")
    return out


# --- mipmaps (v0.16): quads 2 x 2 with helper lanes, levels stacked in a surface, implicit level of detail ---
def ieee_div(a, b):
    """a / b of doubles with the IEEE results of a division by zero (Python raises instead)."""
    if b == 0:
        if a != a or a == 0:
            return math.nan
        return math.copysign(math.inf, a) * math.copysign(1.0, b)
    return a / b


def fma_ieee(a, b, c):
    """v_fma / v_interp of float32: exact a b + c rounded once to float32 (infinity beyond the largest float32), the
    IEEE special values for infinite or NaN operands; denormals flushed (FLOAT_MODE 0)."""
    if all(math.isfinite(v) for v in (a, b, c)):
        r = f32_round(Fraction(a) * Fraction(b) + Fraction(c))
        if abs(r) >= 2.0 ** 128:
            r = math.copysign(math.inf, r)
        return flush(r)
    return flush(a * b + c)  # double arithmetic gives the same infinity or NaN


def raster_quads(a, b, c, width, height, one):
    """Quads 2 x 2 (top-left corner (qx, qy) even) of triangle a, b, c (docs/gpu-rdna.md section 15): the quads of
    the pixels whose centre lies in the triangle's bounding box, in rows, those with at least one covered pixel
    (top-left rule). Yields qx, qy, mask (bit k: pixel (qx + k % 2, qy + k / 2) covered) and the weights (la, lb, lc)
    of the 4 pixels, of the covered ones and of the others (edge functions at their centre: extrapolated)."""
    def edge(p, q, x, y):
        return (q[0] - p[0]) * (y - p[1]) - (q[1] - p[1]) * (x - p[0])
    area = edge(a, b, c[0], c[1])
    if area == 0:
        return
    oa, ob, oc = (a, b, c) if area > 0 else (a, c, b)
    def owned(p, q):
        dy, dx = q[1] - p[1], q[0] - p[0]
        return dy < 0 or (dy == 0 and dx > 0)
    edges = [(ob, oc), (oc, oa), (oa, ob)]
    half = one // 2
    xs, ys = [a[0], b[0], c[0]], [a[1], b[1], c[1]]
    x0 = max(0, -((half - min(xs)) // one))
    x1 = min(width - 1, (max(xs) - half) // one)
    y0 = max(0, -((half - min(ys)) // one))
    y1 = min(height - 1, (max(ys) - half) // one)
    if x0 > x1 or y0 > y1:
        return
    for qy in range(y0 & ~1, y1 + 1, 2):
        for qx in range(x0 & ~1, x1 + 1, 2):
            mask, weights = 0, []
            for k in range(4):
                px, py = qx + (k & 1), qy + (k >> 1)
                cx, cy = one * px + half, one * py + half
                inside = 0 <= px < width and 0 <= py < height
                if inside and not any(edge(p, q, cx, cy) < 0 or (edge(p, q, cx, cy) == 0 and not owned(p, q)) for p, q in edges):
                    mask |= 1 << k
                weights.append((edge(b, c, cx, cy) / area, edge(c, a, cx, cy) / area, edge(a, b, cx, cy) / area))
            if mask:
                yield qx, qy, mask, weights


def quad_lod(s, t, w0, h0):
    """Level of detail of a quad from the coordinates of its top-left, top-right and bottom-left lanes (doubles):
    0.5 log2 max(dsdx^2 + dtdx^2, dsdy^2 + dtdy^2), derivatives in texels of level 0; NaN when one is NaN."""
    dsdx, dtdx = (s[1] - s[0]) * w0, (t[1] - t[0]) * h0
    dsdy, dtdy = (s[2] - s[0]) * w0, (t[2] - t[0]) * h0
    x, y = dsdx * dsdx + dtdx * dtdx, dsdy * dsdy + dtdy * dtdy
    if x != x or y != y:
        return math.nan
    m = y if x < y else x
    return -math.inf if m == 0 else 0.5 * math.log2(m)


def sample_mip(levels, state, s, t, lam):
    """A texture of levels [(texels, w, h)] sampled at the level of detail lam (docs/gpu-rdna.md section 15): NaN -> 0,
    d = lam clamped to [0, q] (q = last level, at most the sampler's levels - 1); bit 5 clear: level 0 if d <= 0.5,
    else ceil(d + 0.5) - 1; bit 5 set: levels floor(d) and min(floor(d) + 1, q) weighted 1 - delta and delta =
    float32(d - floor(d)), (1 - delta) a + delta b in float32 (level floor(d) alone when delta = 0)."""
    q = min(len(levels), ((state >> 6) & 15) + 1) - 1
    if lam != lam:
        lam = 0.0
    d = min(max(lam, 0.0), float(q))
    if not state & 32:
        return sample(*levels[0 if d <= 0.5 else math.ceil(d + 0.5) - 1], state, s, t)
    hi = math.floor(d)
    lo = min(hi + 1, q)
    delta = f32(d - hi)
    a = sample(*levels[hi], state, s, t)
    if delta == 0:
        return a
    b = sample(*levels[lo], state, s, t)
    keep = f32(1.0 - delta)
    return [f32(f32(keep * a[c]) + f32(delta * b[c])) for c in range(4)]


def mipmaps():
    """The x86-64 program mipmaps (v0.16): textures of 6 and 5 levels stacked in their surfaces; gfx_ps_sample on a
    square covering the target (4 levels of detail x 8 states), gfx_ps_mip (implicit level of detail of interpolated
    coordinates in perspective, helper lanes of the quads included), gfx_ps_mip_bias (image_sample_b) and
    gfx_ps_sample_uv (image_sample_l, image_sample_lz) on triangles in perspective, gfx_ps_mip_bias on the square at
    the exact thresholds of the nearest level, from the LLVM IR sources and docs/gpu-rdna.md sections 11 to 15."""
    st = [0x3A7B0016F00D]
    def nxt():
        st[0] = (st[0] * 6364136223846793005 + 1442695040888963407) & M64
        return st[0] >> 33
    W, H, N = 64, 48, 60
    def chain(w, h, count):
        levels = []
        for l in range(count):
            lw, lh = max(1, w >> l), max(1, h >> l)
            levels.append(([nxt() & M32 for _ in range(lw * lh)], lw, lh))
        return levels
    texa = chain(32, 24, 6)  # surface 3, 32 x 47
    texb = chain(16, 8, 5)   # surface 4, 16 x 16
    def state(bilinear, au, av, mip_linear, levels):
        return bilinear | au << 1 | av << 3 | mip_linear << 5 | (levels - 1) << 6

    def fl(x):  # float mode 0x00: f32 denormals flushed, overflow to infinity
        return flush(f32s(x))
    def vertex(x, y, w):
        v = [f32(x * w), f32(y * w), f32(0.5 * w), w]
        v += [f32_round(Fraction(nxt() % 256, 255)) for _ in range(4)]
        v += [float(nxt() % 1024) / 1024.0, float(nxt() % 1024) / 1024.0, 0.0, 0.0]
        return v
    def bits(u):
        return struct.unpack("<f", struct.pack("<I", u))[0]
    def image_hash(px):
        return fnv(b"".join(v.to_bytes(4, "little") for v in px))

    out = "chargement : 0\n"
    # The square: gfx_ps_sample reads only the pixel position, every pixel drawn once; the level of detail of each
    # quad from the positions of its pixels (all covered by one of the two triangles or the other, the same lanes).
    for _ in range(6):
        vertex(0.0, 0.0, 1.0)
    sets = [(0x3C800000, 0xBE800000, 0x3D000000, 0x3DCCCCCD), (0x3DC00000, 0x00000000, 0x3D800000, 0xBE99999A),
            (0x3E800000, 0x3E000000, 0x3F000000, 0x00000000), (0x40000000, 0x00000000, 0x3D000000, 0x3F333333)]
    for mip in range(2):
        hashes = b""
        for cb in sets:
            c = [bits(v) for v in cb]
            sx = [fl(fl((x + 0.5) * c[0]) + c[1]) for x in range(W)]
            ty = [fl(fl((y + 0.5) * c[2]) + c[3]) for y in range(H)]
            for filt in range(2):
                for mode in (0, 2):
                    stt = state(filt, mode, mode, mip, 6)
                    px = [0] * (W * H)
                    for qy in range(0, H, 2):
                        for qx in range(0, W, 2):
                            lam = quad_lod([sx[qx], sx[qx + 1], sx[qx]], [ty[qy], ty[qy], ty[qy + 1]], 32.0, 24.0)
                            for k in range(4):
                                x, y = qx + (k & 1), qy + (k >> 1)
                                px[y * W + x] = outf(sample_mip(texa, stt, sx[x], ty[y], lam))
                    hashes += image_hash(px).to_bytes(8, "little")
        label = "lineaire entre niveaux" if mip else "niveau le plus proche"
        out += f"{label} (4 niveaux de detail x 4 etats) : {fnv(hashes)}\n"

    # Triangles in perspective: the quads of each (sub-)triangle, (i, j) of their 4 lanes (perspective-correct,
    # extrapolated for the helper lanes: infinite or NaN possible), u, v and the colour interpolated (v_interp_p1
    # then v_interp_p2, fused). The same for the three pixel shaders.
    vb = []
    for _ in range(N):
        xs = float(nxt() % (96 * 16) - 16 * 16) / 16.0
        ys = float(nxt() % (72 * 16) - 12 * 16) / 16.0
        w = 0.5 * 2.0 ** (nxt() % 4)
        vb.append(vertex(f32(f32(xs / 32.0) - 1.0), f32(f32(ys / 24.0) - 1.0), w))
    def interp(params, attr, chan, i, j):
        p0, p1, p2 = (params[k][attr][chan] for k in range(3))
        return fma_ieee(fl(p2 - p0), j, fma_ieee(fl(p1 - p0), i, p0))
    def build_quads(vertices):  # (qx, qy, mask, [(u, v, r, g, b)] x 4)
        quads = []
        for t0 in range(0, len(vertices), 3):
            tri = [(v[0:4], [v[4:8], [v[8], v[9], 0.0, 1.0]]) for v in vertices[t0:t0 + 3]]  # gfx_vs_basic
            poly, _ = clip_polygon([(tri[k][0], [1.0 if c == k else 0.0 for c in range(3)]) for k in range(3)], True)
            params = [p for _, p in tri]
            for f in range(1, len(poly) - 1):
                sub = [poly[0], poly[f], poly[f + 1]]
                screen, ws = [], []
                for pos, _ in sub:
                    x, y, z, w = pos
                    fx = f32(f32(32.0 * f32(x / w)) + 32.0)
                    fy = f32(f32(24.0 * f32(y / w)) + 24.0)
                    screen.append((round(fx * 256.0), round(fy * 256.0)))
                    ws.append(w)
                def compose(cf, corner):
                    return cf[0] * sub[0][1][corner] + cf[1] * sub[1][1][corner] + cf[2] * sub[2][1][corner]
                for qx, qy, mask, weights in raster_quads(screen[0], screen[1], screen[2], W, H, 256):
                    lanes = []
                    for la, lb, lc in weights:
                        qa, qb, qc = la / ws[0], lb / ws[1], lc / ws[2]
                        total = qa + qb + qc
                        beta = (ieee_div(qa, total), ieee_div(qb, total), ieee_div(qc, total))
                        i, j = f32s(compose(beta, 1)), f32s(compose(beta, 2))
                        lanes.append([interp(params, 1, 0, i, j), interp(params, 1, 1, i, j)] +
                                     [interp(params, 0, ch, i, j) for ch in range(3)])
                    quads.append((qx, qy, mask, lanes))
        return quads
    quads = build_quads(vb)

    def scene(shade, drawn=None):
        px = [0xFF302010] * (W * H)
        for qx, qy, mask, lanes in quads if drawn is None else drawn:
            colours = shade(lanes, mask)
            for k in range(4):
                if mask >> k & 1:
                    px[(qy + (k >> 1)) * W + qx + (k & 1)] = outf(colours[k])
        return image_hash(px).to_bytes(8, "little")

    def mip_shader(levels, stt, c, bias):  # gfx_ps_mip (bias None) and gfx_ps_mip_bias
        def shade(lanes, mask):
            s = [fl(fl(c[0] * ln[0]) + c[1]) for ln in lanes]
            t = [fl(fl(c[2] * ln[1]) + c[3]) for ln in lanes]
            lam = quad_lod(s, t, float(levels[0][1]), float(levels[0][2]))
            if bias is not None:
                lam += min(max(bias, -16.0), 16.0)
            return [sample_mip(levels, stt, s[k], t[k], lam) if mask >> k & 1 else None for k in range(4)]
        return shade

    hashes = b""
    for c in ((3.0, -1.0, 2.5, -0.75), (9.0, 0.0, 7.0, 0.0)):
        for stt in (state(0, 0, 0, 0, 6), state(1, 0, 0, 1, 6), state(1, 2, 2, 0, 6), state(0, 1, 1, 1, 6)):
            hashes += scene(mip_shader(texa, stt, c, None))
    out += f"image_sample, LOD implicite (perspective, 2 echelles x 4 etats) : {fnv(hashes)}\n"
    hashes = b""
    for bias in (-1.5, 0.75, 2.25):
        for stt in (state(1, 0, 0, 1, 5), state(0, 2, 0, 0, 5)):
            hashes += scene(mip_shader(texb, stt, (2.0, 0.0, 2.0, 0.0), bias))
    out += f"image_sample_b (biais -1.5, 0.75, 2.25 x 2 etats) : {fnv(hashes)}\n"

    def uv_shader(lod):  # gfx_ps_sample_uv: image_sample_l (LOD c4) of texture 1, image_sample_lz of texture 2 at (t, s)
        def shade(lanes, mask):
            res = []
            for k, (u, v, r, g, b) in enumerate(lanes):
                if not mask >> k & 1:
                    res.append(None)
                    continue
                s = fl(fl(u * 3.0) + -1.0)
                t = fl(fl(v * 2.5) + -0.75)
                a = sample_mip(texa, state(1, 0, 2, 1, 6), s, t, lod)
                bb = sample_mip(texb, state(0, 2, 1, 0, 5), t, s, 0.0)
                res.append([fl(a[0] * r), fl(a[1] * g), fl(bb[2] * b), bb[3]])
            return res
        return shade
    hashes = b""
    for lod in (0x3F19999A, 0x4019999A):
        hashes += scene(uv_shader(bits(lod)))
    out += f"image_sample_l et image_sample_lz (LOD 0.6 et 2.4) : {fnv(hashes)}\n"
    # Exact thresholds of the nearest level: the square, u = (x + 1) / 2, v = 0, white; gfx_ps_mip_bias at s = 4u,
    # t = 0.25 on texture B: level of detail 0 on every quad, d = the bias.
    square = [[float(x), float(y), 0.5, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0 if x > 0 else 0.0, 0.0, 0.0, 0.0]
              for x, y in ((-1, -1), (1, -1), (-1, 1), (1, -1), (1, 1), (-1, 1))]
    square_quads = build_quads(square)
    hashes = b""
    for bias in (0.5, 1.5, 2.5, 3.5):
        for stt in (state(0, 0, 0, 0, 5), state(1, 2, 2, 0, 5)):
            hashes += scene(mip_shader(texb, stt, (4.0, 0.0, 0.0, 0.25), bias), square_quads)
    out += f"seuils du niveau le plus proche (biais 0.5 a 3.5 x 2 etats) : {fnv(hashes)}\n"
    out += ("3 niveaux dans les 47 lignes de la surface : -22\n5 niveaux pour un niveau 0 de 4 x 4 : -22\n"
            "bits 31 a 18 : -22\n")
    return out


def derivatives():
    """The x86-64 program derivatives (v0.17): exchanges between the lanes of the quads 2 x 2 in pixel shaders.
    gfx_ps_deriv (DPP quad_perm in whole quad mode: the fine derivatives of f = (x x) c0 + y c1 from the pixel centre,
    the coarse ones of u interpolated) on 4 targets, so clipped at the view volume (no guard band), on a square
    covering the target then on triangles in perspective; gfx_ps_swizzle (exact mode: ds_swizzle_b32 and DPP with
    bound_ctrl read 0 from a lane outside EXEC, DPP without it keeps the value of the lane); gfx_ps_grad
    (image_sample_d: the level of detail from the derivatives given, per lane). From the LLVM IR sources and
    docs/gpu-rdna.md sections 11 to 16."""
    st = [0x3A7B0017DE21]
    def nxt():
        st[0] = (st[0] * 6364136223846793005 + 1442695040888963407) & M64
        return st[0] >> 33
    W, H, N = 64, 48, 72
    texa = []
    for l in range(6):  # surface 3, 32 x 47
        lw, lh = max(1, 32 >> l), max(1, 24 >> l)
        texa.append(([nxt() & M32 for _ in range(lw * lh)], lw, lh))
    def state(bilinear, au, av, mip_linear, levels):
        return bilinear | au << 1 | av << 3 | mip_linear << 5 | (levels - 1) << 6
    def fl(x):  # float mode 0x00: f32 denormals flushed, overflow to infinity
        return flush(f32s(x))
    def vertex(x, y, w):
        v = [f32(x * w), f32(y * w), f32(0.5 * w), w]
        v += [f32_round(Fraction(nxt() % 256, 255)) for _ in range(4)]
        v += [float(nxt() % 1024) / 1024.0, float(nxt() % 1024) / 1024.0, 0.0, 0.0]
        return v
    def bits(u):
        return struct.unpack("<f", struct.pack("<I", u))[0]
    def word(x):
        return struct.unpack("<I", struct.pack("<f", x))[0]
    def image_hash(px):
        return fnv(b"".join(v.to_bytes(4, "little") for v in px))
    def interp(params, attr, chan, i, j):
        p0, p1, p2 = (params[k][attr][chan] for k in range(3))
        return fma_ieee(fl(p2 - p0), j, fma_ieee(fl(p1 - p0), i, p0))
    def build_quads(vertices, guard):  # (qx, qy, mask, [(x, y, u, v)] x 4): the 4 lanes of each quad
        quads = []
        for t0 in range(0, len(vertices), 3):
            tri = [(v[0:4], [v[4:8], [v[8], v[9], 0.0, 1.0]]) for v in vertices[t0:t0 + 3]]  # gfx_vs_basic
            poly, _ = clip_polygon([(tri[k][0], [1.0 if c == k else 0.0 for c in range(3)]) for k in range(3)], guard)
            params = [p for _, p in tri]
            for f in range(1, len(poly) - 1):
                sub = [poly[0], poly[f], poly[f + 1]]
                screen, ws = [], []
                for pos, _ in sub:
                    x, y, z, w = pos
                    fx = f32(f32(32.0 * f32(x / w)) + 32.0)
                    fy = f32(f32(24.0 * f32(y / w)) + 24.0)
                    screen.append((round(fx * 256.0), round(fy * 256.0)))
                    ws.append(w)
                def compose(cf, corner):
                    return cf[0] * sub[0][1][corner] + cf[1] * sub[1][1][corner] + cf[2] * sub[2][1][corner]
                for qx, qy, mask, weights in raster_quads(screen[0], screen[1], screen[2], W, H, 256):
                    lanes = []
                    for k, (la, lb, lc) in enumerate(weights):
                        qa, qb, qc = la / ws[0], lb / ws[1], lc / ws[2]
                        total = qa + qb + qc
                        beta = (ieee_div(qa, total), ieee_div(qb, total), ieee_div(qc, total))
                        i, j = f32s(compose(beta, 1)), f32s(compose(beta, 2))
                        lanes.append((qx + (k & 1) + 0.5, qy + (k >> 1) + 0.5, interp(params, 1, 0, i, j), interp(params, 1, 1, i, j)))
                    quads.append((qx, qy, mask, lanes))
        return quads
    right, left, bottom, top = (1, 1, 3, 3), (0, 0, 2, 2), (2, 3, 2, 3), (0, 1, 0, 1)

    def deriv(quads, c0, c1):  # gfx_ps_deriv: the 4 targets, each pixel holding the 32 bits of its float
        imgs = [[0xFF302010] * (W * H) for _ in range(4)]
        for qx, qy, mask, lanes in quads:
            f = [fl(fl(fl(x * x) * c0) + fl(y * c1)) for x, y, _, _ in lanes]
            u = [ln[2] for ln in lanes]
            for k in range(4):
                if mask >> k & 1:
                    p = (qy + (k >> 1)) * W + qx + (k & 1)
                    imgs[0][p] = word(fl(f[right[k]] - f[left[k]]))
                    imgs[1][p] = word(fl(f[bottom[k]] - f[top[k]]))
                    imgs[2][p] = word(fl(u[1] - u[0]))
                    imgs[3][p] = word(fl(u[2] - u[0]))
        return fnv(b"".join(v.to_bytes(4, "little") for img in imgs for v in img))

    def swizzle(quads, c0):  # gfx_ps_swizzle in exact mode
        px = [0xFF302010] * (W * H)
        for qx, qy, mask, lanes in quads:
            n = [1 + (int(x) % 16) + 16 * (int(y) % 8) for x, y, _, _ in lanes]
            def read(lane, otherwise):
                return n[lane] if mask >> lane & 1 else otherwise
            for k in range(4):
                if mask >> k & 1:
                    r, g = read((1, 0, 3, 2)[k], 0), read((3, 3, 0, 0)[k], 0)
                    b, a = read((2, 3, 0, 1)[k], c0), read((3, 2, 1, 0)[k], 0)
                    px[(qy + (k >> 1)) * W + qx + (k & 1)] = r | g << 8 | b << 16 | a << 24
        return image_hash(px)

    def grad(quads, stt, c):  # gfx_ps_grad: image_sample_d of texture A at (s, t), the derivatives given
        px = [0xFF302010] * (W * H)
        for qx, qy, mask, lanes in quads:
            s = [fl(fl(ln[2] * c[0]) + c[1]) for ln in lanes]
            t = [fl(fl(ln[3] * c[2]) + c[3]) for ln in lanes]
            for k in range(4):
                if not mask >> k & 1:
                    continue
                sdx, tdx = fl(s[right[k]] - s[left[k]]), fl(t[right[k]] - t[left[k]])
                sdy, tdy = fl(s[bottom[k]] - s[top[k]]), fl(t[bottom[k]] - t[top[k]])
                dsdx, dtdx = fl(fl(sdx * c[4]) + c[6]), fl(tdx * c[4])
                dsdy, dtdy = fl(sdy * c[5]), fl(fl(tdy * c[5]) + c[7])
                a, b, cc, d = dsdx * 32.0, dtdx * 24.0, dsdy * 32.0, dtdy * 24.0
                x2, y2 = a * a + b * b, cc * cc + d * d
                m = y2 if x2 < y2 else x2
                lam = math.nan if x2 != x2 or y2 != y2 else (-math.inf if m == 0 else 0.5 * math.log2(m))
                px[(qy + (k >> 1)) * W + qx + (k & 1)] = outf(sample_mip(texa, stt, s[k], t[k], lam))
        return image_hash(px)

    out = "chargement : 0\n"
    corners = ((-1, -1), (1, -1), (-1, 1), (1, -1), (1, 1), (-1, 1))
    square = [vertex(float(x), float(y), 1.0) for x, y in corners]
    out += f"derivees fines et grossieres, carre (4 cibles) : {deriv(build_quads(square, False), 1 / 64, 1 / 32)}\n"
    vb = []
    for _ in range(N):
        xs = float(nxt() % (96 * 16) - 16 * 16) / 16.0
        ys = float(nxt() % (72 * 16) - 12 * 16) / 16.0
        w = 0.5 * 2.0 ** (nxt() % 4)
        vb.append(vertex(f32(f32(xs / 32.0) - 1.0), f32(f32(ys / 24.0) - 1.0), w))
    clipped, guarded = build_quads(vb, False), build_quads(vb, True)
    out += f"derivees fines et grossieres, perspective (4 cibles, decoupage) : {deriv(clipped, bits(0x40466666), bits(0xBF333333))}\n"
    out += f"ds_swizzle et DPP en mode exact (perspective) : {swizzle(guarded, 200)}\n"
    states = (state(0, 0, 0, 0, 6), state(1, 0, 0, 1, 6), state(1, 2, 2, 0, 6), state(0, 1, 1, 1, 6))
    hashes = b""
    for c6, c7 in ((0x3D28E5A3, 0xBD9F3CD5), (0x3DCFEFC6, 0xBDC40B66), (0x3E93088C, 0xBF815755)):
        c = (3.0, -1.0, 2.5, -0.75, 0.0, 0.0, bits(c6), bits(c7))
        for stt in states:
            hashes += grad(guarded, stt, c).to_bytes(8, "little")
    out += f"image_sample_d, derivees constantes (3 niveaux de detail x 4 etats) : {fnv(hashes)}\n"
    hashes = b""
    for stt in states:
        hashes += grad(guarded, stt, (3.0, -1.0, 2.5, -0.75, 1.0, 1.0, 0.0, 0.0)).to_bytes(8, "little")
    out += f"image_sample_d, derivees fines (4 etats) : {fnv(hashes)}\n"
    out += ("DPP row_shl dans un shader de pixels : -22\nbranchement et echange dans un quad : -22\n"
            "DPP quad_perm sur une partie des rangees : -22\n")
    return out


if __name__ == "__main__":
    which = sys.argv[1:] or ["vector", "calls", "gpu", "shaders", "rdna", "compute", "graphics", "scene3d", "gbuffer", "sampling",
                             "mipmaps", "derivatives"]
    for name in which:
        sys.stdout.write({"vector": vector, "calls": calls, "gpu": gpu, "shaders": shaders, "rdna": rdna,
                          "compute": compute, "graphics": graphics, "scene3d": scene3d, "gbuffer": gbuffer,
                          "sampling": sampling, "mipmaps": mipmaps, "derivatives": derivatives}[name]())
        if name == "scene3d":  # clipping counts of the reference renderer, for the test of the program
            c = CLIP3D
            sys.stderr.write(f"decoupage : {c['triangles']} triangles, {c['inside']} entiers, {c['clipped']} decoupes "
                             f"en {c['produced']}, {c['rejected']} rejetes, {c['dropped']} ecartes\n")
        if name == "gbuffer":
            c = CLIPMRT
            sys.stderr.write(f"decoupage : {c['triangles']} triangles, {c['inside']} entiers, {c['clipped']} decoupes "
                             f"en {c['produced']}, {c['rejected']} rejetes, {c['dropped']} ecartes, {c['culled']} elimines\n")
