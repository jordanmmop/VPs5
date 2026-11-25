// Pointeurs globaux (tables de fonctions et de chaines) : en version PIE, le
// lieur produit des relocations R_X86_64_RELATIVE que le chargeur doit appliquer.
// Utilise aussi .bss (zones a zero) et .rodata.
#include "ps5v_test_abi.h"

static u64 square(u64 x) { return x * x; }
static u64 twice(u64 x) { return x + x; }
static u64 plus_one(u64 x) { return x + 1; }

typedef u64 (*op_fn)(u64);
// Modifiable global tables: the compiler cannot fold them, so the loader must
// relocate the pointers they contain when the program is position-independent.
op_fn operations[3] = {square, twice, plus_one};
const char* names[3] = {"carre", "double", "plus un"};
static u64 results[64];  // .bss

void _start(void) {
    u64 checksum = 0;
    for (u64 i = 0; i < 3; ++i) {
        results[i] = operations[i](7);
        ps5v_puts(names[i]);
        ps5v_puts(" (7) = ");
        ps5v_print_u64(results[i]);
        ps5v_putchar('\n');
        checksum += results[i];
    }
    for (u64 i = 3; i < 64; ++i) checksum += results[i];  // must still be zero
    ps5v_exit((i64)checksum);  // 49 + 14 + 8 = 71
}
