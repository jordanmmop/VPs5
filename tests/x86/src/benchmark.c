// Charge de calcul deterministe pour comparer l'interpreteur et l'execution
// native : crible d'Eratosthene (memoire, branches), hachage xorshift (calcul
// entier 64 bits, multiplications) et produit scalaire flottant (AVX2 / FMA).
#include "ps5v_test_abi.h"

#define SIEVE_LIMIT 1000000
#define HASH_ROUNDS 3000000
#define DOT_SIZE 4096
#define DOT_ROUNDS 64

static unsigned char composite[SIEVE_LIMIT + 1];  // .bss
static float vec_a[DOT_SIZE] __attribute__((aligned(32)));
static float vec_b[DOT_SIZE] __attribute__((aligned(32)));

static u64 count_primes(void) {
    u64 count = 0;
    for (u64 i = 2; i <= SIEVE_LIMIT; ++i) {
        if (composite[i]) continue;
        ++count;
        for (u64 j = i * i; j <= SIEVE_LIMIT; j += i) composite[j] = 1;
    }
    return count;
}

static u64 hash_rounds(void) {
    u64 x = 0x9E3779B97F4A7C15ULL, acc = 0;
    for (u64 i = 0; i < HASH_ROUNDS; ++i) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        acc += (x * 0x2545F4914F6CDD1DULL) >> 32;
    }
    return acc;
}

static u64 dot_rounds(void) {
    for (int i = 0; i < DOT_SIZE; ++i) {
        vec_a[i] = (float)(i % 17) * 0.25f;
        vec_b[i] = (float)(i % 13) * 0.5f;
    }
    float total = 0;
    for (int r = 0; r < DOT_ROUNDS; ++r) {
        float sum = 0;
        for (int i = 0; i < DOT_SIZE; ++i) sum += vec_a[i] * vec_b[i];
        total += sum;
    }
    return (u64)total;
}

void _start(void) {
    ps5v_puts("nombres premiers <= 1000000 : ");
    ps5v_print_u64(count_primes());
    ps5v_puts("\nhachage xorshift : ");
    ps5v_print_u64(hash_rounds());
    ps5v_puts("\nproduit scalaire : ");
    ps5v_print_u64(dot_rounds());
    ps5v_putchar('\n');
    ps5v_exit(0);
}
