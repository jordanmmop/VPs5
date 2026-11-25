// Calcul vectoriel (AVX2 / FMA, extensions disponibles sur Zen 2) : exerce le
// decodeur sur des instructions VEX.
#include "ps5v_test_abi.h"

typedef float v8f __attribute__((vector_size(32)));

static float data_a[256] __attribute__((aligned(32)));
static float data_b[256] __attribute__((aligned(32)));

void _start(void) {
    for (int i = 0; i < 256; ++i) {
        data_a[i] = (float)i;
        data_b[i] = 0.5f;
    }
    v8f acc = {0, 0, 0, 0, 0, 0, 0, 0};
    for (int i = 0; i < 256; i += 8) {
        v8f a = *(const v8f*)&data_a[i];
        v8f b = *(const v8f*)&data_b[i];
        acc += a * b;  // vfmadd231ps avec -mfma
    }
    float sum = 0;
    for (int i = 0; i < 8; ++i) sum += acc[i];
    ps5v_print_u64((u64)sum);  // 0.5 * (0 + ... + 255) = 16320
    ps5v_putchar('\n');
    ps5v_exit(0);
}
