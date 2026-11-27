// Calcul vectoriel plus long (v0.7) : AVX2 / FMA en simple et double precision
// et en entiers. Les valeurs sont choisies pour que tous les calculs flottants
// soient exacts : la sortie est verifiee en Python, independamment de
// l'emulateur et du processeur (scripts/x86-test-outputs.py).
#include "ps5v_test_abi.h"

typedef float v8f __attribute__((vector_size(32)));
typedef double v4d __attribute__((vector_size(32)));
typedef unsigned int v8u __attribute__((vector_size(32)));
typedef int v8i __attribute__((vector_size(32)));

#define N 64
static float A[N][N] __attribute__((aligned(32)));
static float B[N][N] __attribute__((aligned(32)));
static float C[N][N] __attribute__((aligned(32)));
static double X[1024] __attribute__((aligned(32)));
static double Y[1024] __attribute__((aligned(32)));
static float Q[4096] __attribute__((aligned(32)));

static void print_line(const char* label, i64 v) {
    ps5v_puts(label);
    if (v < 0) {
        ps5v_putchar('-');
        v = -v;
    }
    ps5v_print_u64((u64)v);
    ps5v_putchar('\n');
}

// C = A * B, 8 colonnes a la fois (vbroadcastss + vfmadd231ps).
__attribute__((noinline)) static void matmul(void) {
    for (int i = 0; i < N; ++i) {
        for (int j = 0; j < N; j += 8) {
            v8f acc = {0, 0, 0, 0, 0, 0, 0, 0};
            for (int k = 0; k < N; ++k) {
                const float a = A[i][k];
                const v8f av = {a, a, a, a, a, a, a, a};
                acc += av * *(const v8f*)&B[k][j];
            }
            *(v8f*)&C[i][j] = acc;
        }
    }
}

void _start(void) {
    // 1. Produits de matrices a coefficients entiers (|C| <= 4096 : exact en float).
    for (int k = 0; k < N; ++k) {
        for (int j = 0; j < N; ++j) B[k][j] = (float)((k * 5 + j * 11) % 13 - 6);
    }
    i64 matrix = 0;
    for (int round = 0; round < 40; ++round) {
        for (int i = 0; i < N; ++i) {
            for (int k = 0; k < N; ++k) A[i][k] = (float)((i * 7 + k * 3 + round) % 17 - 8);
        }
        matmul();
        for (int i = 0; i < N; ++i) {
            for (int j = 0; j < N; ++j) matrix += (i64)C[i][j] * ((i ^ j) & 7);
        }
    }
    print_line("produits de matrices : ", matrix);

    // 2. Produit scalaire en double (multiples de 0,25 : exact).
    for (int i = 0; i < 1024; ++i) {
        X[i] = i * 0.25;
        Y[i] = (double)(i % 7 - 3);
    }
    double dot = 0;
    for (int r = 0; r < 200; ++r) {
        v4d acc = {0, 0, 0, 0};
        for (int i = 0; i < 1024; i += 4) acc += *(const v4d*)&X[i] * *(const v4d*)&Y[i];
        dot += acc[0] + acc[1] + acc[2] + acc[3];
        X[r] += 1.0;
    }
    print_line("produit scalaire x4 : ", (i64)(dot * 4));

    // 3. Generateur xorshift sur 8 voies de 32 bits.
    v8u s = {1, 2, 3, 4, 5, 6, 7, 8};
    v8u sum = {0, 0, 0, 0, 0, 0, 0, 0};
    for (int i = 0; i < 300000; ++i) {
        s ^= s << 13;
        s ^= s >> 17;
        s ^= s << 5;
        sum += s;
    }
    u64 lanes = 0;
    for (int i = 0; i < 8; ++i) lanes = lanes * 31 + sum[i];
    print_line("xorshift 8 voies : ", (i64)lanes);

    // 4. Divisions vectorielles tronquees : trunc(x / 3) = x div 3 pour 0 <= x < 2^22.
    for (int i = 0; i < 4096; ++i) Q[i] = (float)(i * 37 % 100003);
    i64 quotients = 0;
    for (int r = 0; r < 20; ++r) {
        const float d = (float)(3 + r);
        const v8f dv = {d, d, d, d, d, d, d, d};
        v8i acc = {0, 0, 0, 0, 0, 0, 0, 0};
        for (int i = 0; i < 4096; i += 8) acc += __builtin_convertvector(*(const v8f*)&Q[i] / dv, v8i);
        for (int i = 0; i < 8; ++i) quotients += acc[i];
    }
    print_line("quotients tronques : ", quotients);
    ps5v_exit(0);
}
