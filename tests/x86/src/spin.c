// Boucle sans fin : arretee par le budget d'instructions (interpreteur) ou par
// le delai (execution native).
#include "ps5v_test_abi.h"

static volatile u64 counter;

void _start(void) {
    ps5v_puts("boucle infinie\n");
    for (;;) ++counter;
}
