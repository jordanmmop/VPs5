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


if __name__ == "__main__":
    which = sys.argv[1:] or ["vector", "calls"]
    for name in which:
        sys.stdout.write({"vector": vector, "calls": calls}[name]())
