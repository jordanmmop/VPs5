// Ecrit a une adresse non mappee : l'interpreteur et l'execution native doivent
// signaler une faute (et rien n'est affiche apres).
#include "ps5v_test_abi.h"

static volatile u64 bad_address = 0x10;  // lue a l'execution : le compilateur ne peut rien deduire

void _start(void) {
    ps5v_puts("avant la faute\n");
    *(volatile u64*)bad_address = 42;
    ps5v_puts("jamais affiche\n");
    ps5v_exit(1);
}
