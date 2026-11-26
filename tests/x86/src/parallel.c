// Charge de calcul partagee entre 8 threads (mesure de l'acceleration multi-coeur) :
// le resultat ne depend pas du nombre de coeurs.
#include "ps5v_system.h"

#define WORKERS 8
#define ROUNDS 500000

static u64 results[WORKERS];

static u64 worker(u64 index) {
    u64 x = 0x9E3779B97F4A7C15ULL ^ (index * 0x2545F4914F6CDD1DULL), acc = 0;
    for (u64 i = 0; i < ROUNDS; ++i) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        acc += x >> 40;
    }
    results[index] = acc;
    return 0;
}

void _start(void) {
    i64 ids[WORKERS];
    for (u64 t = 0; t < WORKERS; ++t) ids[t] = ps5v_thread_create(worker, t);
    for (int t = 0; t < WORKERS; ++t) ps5v_thread_join(ids[t]);
    u64 total = 0;
    for (int t = 0; t < WORKERS; ++t) total += results[t];
    ps5v_print_line("total : ", total);
    ps5v_exit(0);
}
