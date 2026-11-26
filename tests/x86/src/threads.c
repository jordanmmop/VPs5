// Threads sur plusieurs coeurs : compteur atomique (lock xadd), compteur protege
// par un mutex a futex, maximum par compare-and-swap, sommes partielles.
#include "ps5v_system.h"

#define THREADS 8
#define ATOMIC_ROUNDS 20000
#define LOCKED_ROUNDS 5000
#define SLICE 4096

static u64 atomic_counter;
static u64 locked_counter;
static ps5v_mutex mutex;
static u64 maximum;
static u32 data[THREADS * SLICE];
static u64 partial[THREADS];

static u64 worker(u64 index) {
    for (u64 i = 0; i < ATOMIC_ROUNDS; ++i) __atomic_fetch_add(&atomic_counter, 1, __ATOMIC_SEQ_CST);
    for (u64 i = 0; i < LOCKED_ROUNDS; ++i) {
        ps5v_mutex_lock(&mutex);
        locked_counter += 1;  // non atomique : protege par le mutex
        ps5v_mutex_unlock(&mutex);
    }
    u64 sum = 0;
    for (u64 i = index * SLICE; i < (index + 1) * SLICE; ++i) sum += data[i];
    partial[index] = sum;
    const u64 candidate = index * 1000 + 7;
    u64 current = __atomic_load_n(&maximum, __ATOMIC_ACQUIRE);
    while (candidate > current &&
           !__atomic_compare_exchange_n(&maximum, &current, candidate, 1, __ATOMIC_SEQ_CST, __ATOMIC_ACQUIRE)) {
    }
    return index + 100;
}

void _start(void) {
    for (u64 i = 0; i < THREADS * SLICE; ++i) data[i] = (u32)(i * 7 + 3);
    i64 ids[THREADS];
    for (u64 t = 0; t < THREADS; ++t) ids[t] = ps5v_thread_create(worker, t);
    u64 codes = 0;
    for (int t = 0; t < THREADS; ++t) codes += (u64)ps5v_thread_join(ids[t]);
    u64 total = 0;
    for (int t = 0; t < THREADS; ++t) total += partial[t];
    ps5v_print_line("compteur atomique : ", atomic_counter);
    ps5v_print_line("compteur sous mutex : ", locked_counter);
    ps5v_print_line("somme des tranches : ", total);
    ps5v_print_line("maximum : ", maximum);
    ps5v_print_line("codes de sortie : ", codes);
    ps5v_exit(0);
}
