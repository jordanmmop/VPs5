// Appels de fonctions, retours, appels et sauts indirects, divisions (v0.7).
// Les diviseurs sont lus en memoire a l'execution : le compilateur doit emettre
// div / idiv (et non une multiplication par une constante). Sortie verifiee en
// Python (scripts/x86-test-outputs.py).
#include "ps5v_test_abi.h"

typedef unsigned int u32;
typedef int i32;

static u64 divisors[16];      // remplis a l'execution
static i64 sdivisors[8];
static u64 values[6000];

static void print_line(const char* label, i64 v) {
    ps5v_puts(label);
    if (v < 0) {
        ps5v_putchar('-');
        v = -v;
    }
    ps5v_print_u64((u64)v);
    ps5v_putchar('\n');
}

// Appels recursifs : call / ret.
__attribute__((noinline)) static u64 fib(u64 n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }

// Divisions non signees 64 bits (div r64).
__attribute__((noinline)) static u64 gcd(u64 a, u64 b) {
    while (b) {
        const u64 t = a % b;
        a = b;
        b = t;
    }
    return a;
}

// Exponentiation modulaire, module lu a l'execution.
__attribute__((noinline)) static u64 modpow(u64 base, u64 exp, u64 mod) {
    u64 r = 1 % mod;
    base %= mod;
    while (exp) {
        if (exp & 1) r = r * base % mod;
        base = base * base % mod;
        exp >>= 1;
    }
    return r;
}

// Comparateur appele par pointeur (appel indirect).
static int compare_u64(u64 a, u64 b) { return a < b ? -1 : (a > b ? 1 : 0); }

__attribute__((noinline)) static void quicksort(u64* v, i64 lo, i64 hi, int (*cmp)(u64, u64)) {
    while (lo < hi) {
        const u64 pivot = v[lo + (hi - lo) / 2];
        i64 i = lo, j = hi;
        while (i <= j) {
            while (cmp(v[i], pivot) < 0) ++i;
            while (cmp(v[j], pivot) > 0) --j;
            if (i <= j) {
                const u64 t = v[i];
                v[i] = v[j];
                v[j] = t;
                ++i;
                --j;
            }
        }
        if (j - lo < hi - i) {
            quicksort(v, lo, j, cmp);
            lo = i;
        } else {
            quicksort(v, i, hi, cmp);
            hi = j;
        }
    }
}

// Petite machine a pile : le switch devient une table de sauts (saut indirect).
enum { OP_PUSH, OP_ADD, OP_MUL, OP_DUP, OP_SWAP, OP_MOD, OP_SUB, OP_JNZ, OP_HALT };
// acc = 1, compteur = 2000 ; tant que compteur : acc = acc * 7 mod 1000003, compteur -= 1.
static const u32 program[] = {OP_PUSH, 1,       OP_PUSH, 2000,   OP_SWAP, OP_PUSH, 7,      OP_MUL, OP_PUSH, 1000003,
                              OP_MOD,  OP_SWAP, OP_PUSH, 1,      OP_SUB,  OP_DUP,  OP_JNZ, 4,      OP_HALT};

__attribute__((noinline)) static u64 run_vm(void) {
    u64 stack[64];
    int sp = 0;
    u32 pc = 0;
    u64 steps = 0;
    for (;;) {
        ++steps;
        switch (program[pc]) {
            case OP_PUSH: stack[sp++] = program[pc + 1]; pc += 2; break;
            case OP_ADD: --sp; stack[sp - 1] += stack[sp]; ++pc; break;
            case OP_MUL: --sp; stack[sp - 1] *= stack[sp]; ++pc; break;
            case OP_DUP: stack[sp] = stack[sp - 1]; ++sp; ++pc; break;
            case OP_SWAP: { const u64 t = stack[sp - 1]; stack[sp - 1] = stack[sp - 2]; stack[sp - 2] = t; ++pc; break; }
            case OP_MOD: --sp; stack[sp - 1] %= stack[sp]; ++pc; break;
            case OP_SUB: --sp; stack[sp - 1] -= stack[sp]; ++pc; break;
            case OP_JNZ: --sp; pc = stack[sp] ? program[pc + 1] : pc + 2; break;
            default: return stack[sp - 2] * 1000000 + steps;
        }
    }
}

// Table de fonctions (appels indirects par registre).
static u64 op_add(u64 x) { return x + 12345; }
static u64 op_mix(u64 x) { return (x ^ (x >> 7)) * 31; }
static u64 op_rot(u64 x) { return (x << 9) | (x >> 55); }
static u64 op_dec(u64 x) { return x - (x >> 3); }
static u64 (*const ops[4])(u64) = {op_add, op_mix, op_rot, op_dec};

void _start(void) {
    for (int i = 0; i < 16; ++i) divisors[i] = (u64)(i * 7 + 3);
    for (int i = 0; i < 8; ++i) sdivisors[i] = (i & 1) ? -(i64)(i * 3 + 2) : (i64)(i * 5 + 1);

    print_line("fib(24) : ", (i64)fib(24));

    u64 g = 0;
    for (u64 a = 1; a <= 300; ++a) {
        for (u64 b = 1; b <= 300; ++b) g += gcd(a * 7919, b * 104729);
    }
    print_line("somme des pgcd : ", (i64)g);

    u64 mp = 0;
    for (u64 i = 0; i < 3000; ++i) mp += modpow(i + 2, i * 13 + 7, 1000000007ULL - divisors[i & 15]);
    print_line("puissances modulaires : ", (i64)mp);

    i64 sd = 0;
    for (i64 x = -20000; x <= 20000; ++x) {
        const i64 d = sdivisors[x & 7];
        sd += x / d * 3 + x % d;
        const i32 x32 = (i32)(x * 17);
        sd += x32 / (i32)d;
    }
    print_line("divisions signees : ", sd);

    u64 seed = 88172645463325252ULL;
    for (int i = 0; i < 6000; ++i) {
        seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
        values[i] = seed >> 20;
    }
    quicksort(values, 0, 5999, compare_u64);
    u64 sorted = 0;
    for (int i = 0; i < 6000; ++i) sorted = sorted * 1000003 + values[i] % divisors[i & 15];
    print_line("tri par pointeur de fonction : ", (i64)sorted);

    print_line("machine a pile : ", (i64)run_vm());

    u64 x = 1;
    for (u64 i = 0; i < 400000; ++i) x = ops[(x ^ i) & 3](x);
    print_line("appels par table : ", (i64)x);
    ps5v_exit(0);
}
