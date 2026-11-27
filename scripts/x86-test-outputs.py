#!/usr/bin/env python3
"""Expected outputs of the v0.7 x86-64 test programs (tests/x86/src/vector.c
and calls.c), computed here independently of the emulator and of the host CPU.

The programs are written so that every floating-point operation is exact
(small integers, multiples of 0.25, truncated quotients far from integers),
so integer arithmetic in Python gives the exact expected output.
Usage: scripts/x86-test-outputs.py [vector|calls]  (both by default)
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


if __name__ == "__main__":
    which = sys.argv[1:] or ["vector", "calls", "gpu"]
    for name in which:
        sys.stdout.write({"vector": vector, "calls": calls, "gpu": gpu}[name]())
