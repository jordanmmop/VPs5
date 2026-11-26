// Un thread secondaire ecrit a une adresse non mappee : la faute arrete tout le
// processus et indique le thread fautif.
#include "ps5v_system.h"

static volatile u64 bad_address = 0x20;

static u64 faulty(u64 unused) {
    (void)unused;
    *(volatile u64*)bad_address = 1;
    return 0;
}

void _start(void) {
    const i64 id = ps5v_thread_create(faulty, 0);
    ps5v_thread_join(id);
    ps5v_puts("jamais affiche\n");
    ps5v_exit(1);
}
