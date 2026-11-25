// Affiche un message et se termine avec le code 0.
#include "ps5v_test_abi.h"

void _start(void) {
    ps5v_puts("Bonjour depuis un programme x86-64 de test\n");
    ps5v_exit(0);
}
