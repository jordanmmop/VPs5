// Interblocage volontaire : le thread principal attend un thread qui dort sur un
// futex que personne ne reveillera. La couche systeme doit le detecter et le dire.
#include "ps5v_system.h"

static u32 never;

static u64 sleeper(u64 unused) {
    (void)unused;
    ps5v_futex_wait(&never, 0);
    return 0;
}

void _start(void) {
    const i64 id = ps5v_thread_create(sleeper, 0);
    ps5v_puts("attente du thread\n");
    ps5v_thread_join(id);
    ps5v_puts("jamais affiche\n");
    ps5v_exit(1);
}
