// Stockage local aux threads (__thread, segment PT_TLS) : chaque thread a sa copie.
#include "ps5v_system.h"

static __thread u64 counter = 5;  // .tdata (valeur initiale copiee pour chaque thread)
static __thread u64 marker;        // .tbss (zero pour chaque thread)
static u64 results[4];

static u64 worker(u64 index) {
    counter += index * 100;
    marker = index + 1;
    for (int i = 0; i < 1000; ++i) {
        ++counter;
        if (i % 250 == 0) ps5v_yield();  // entrelace les threads, meme sur un seul coeur
    }
    results[index] = counter * 1000 + marker;
    return counter;
}

void _start(void) {
    i64 ids[3];
    for (u64 k = 1; k <= 3; ++k) ids[k - 1] = ps5v_thread_create(worker, k);
    const u64 mine = worker(0);
    for (int k = 0; k < 3; ++k) ps5v_print_line("code de sortie du thread : ", (u64)ps5v_thread_join(ids[k]));
    for (int k = 0; k < 4; ++k) ps5v_print_line("resultat : ", results[k]);
    ps5v_print_line("copie du thread principal : ", mine);
    ps5v_print_line("relue apres les autres threads : ", counter);
    ps5v_exit(0);
}
