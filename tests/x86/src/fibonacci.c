// Affiche les 20 premiers termes de la suite de Fibonacci (boucles, divisions).
#include "ps5v_test_abi.h"

void _start(void) {
    u64 a = 0, b = 1;
    for (int i = 0; i < 20; ++i) {
        ps5v_print_u64(a);
        ps5v_putchar(' ');
        u64 next = a + b;
        a = b;
        b = next;
    }
    ps5v_putchar('\n');
    ps5v_exit(0);
}
