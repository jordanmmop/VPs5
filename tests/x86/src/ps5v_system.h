// ABI de test v2 de PS5 Virtual : couche systeme minimale (v0.5).
// CE N'EST PAS L'INTERFACE SYSTEME DE LA PS5 : convention inventee pour les
// programmes de test du projet (voir docs/x86-system.md).
//   syscall, numero dans rax, arguments dans rdi, rsi, rdx ; resultat dans rax
//   (negatif = code d'erreur).
//   3 map(taille, droits)  4 unmap(adresse, taille)  5 protect(adresse, taille, droits)
//   6 clock()  7 set_fs_base(adresse)  8 thread_create(entree, a0, a1)
//   9 thread_exit(code)  10 thread_join(id)  11 futex_wait(adresse, attendu)
//   12 futex_wake(adresse, nombre)  13 yield()  14 thread_id()  15 core_count()
#pragma once

#include "ps5v_test_abi.h"

typedef unsigned int u32;

#define PS5V_PROT_READ 1
#define PS5V_PROT_WRITE 2

static inline i64 ps5v_syscall3(i64 number, i64 a, i64 b, i64 c) {
    i64 ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(number), "D"(a), "S"(b), "d"(c) : "rcx", "r11", "memory");
    return ret;
}

static inline void* ps5v_map(u64 size, u64 prot) { return (void*)ps5v_syscall3(3, (i64)size, (i64)prot, 0); }
static inline i64 ps5v_unmap(void* p, u64 size) { return ps5v_syscall3(4, (i64)p, (i64)size, 0); }
static inline i64 ps5v_protect(void* p, u64 size, u64 prot) { return ps5v_syscall3(5, (i64)p, (i64)size, (i64)prot); }
static inline u64 ps5v_clock_ns(void) { return (u64)ps5v_syscall3(6, 0, 0, 0); }
static inline i64 ps5v_set_fs_base(void* p) { return ps5v_syscall3(7, (i64)p, 0, 0); }
static inline i64 ps5v_thread_join(i64 id) { return ps5v_syscall3(10, id, 0, 0); }
static inline i64 ps5v_futex_wait(u32* p, u32 expected) { return ps5v_syscall3(11, (i64)p, expected, 0); }
static inline i64 ps5v_futex_wake(u32* p, u64 count) { return ps5v_syscall3(12, (i64)p, (i64)count, 0); }
static inline void ps5v_yield(void) { ps5v_syscall3(13, 0, 0, 0); }
static inline i64 ps5v_thread_id(void) { return ps5v_syscall3(14, 0, 0, 0); }
static inline i64 ps5v_core_count(void) { return ps5v_syscall3(15, 0, 0, 0); }

__attribute__((noreturn)) static inline void ps5v_thread_exit(i64 code) {
    ps5v_syscall3(9, code, 0, 0);
    __builtin_unreachable();
}

// Threads: the system starts the new thread at the trampoline with RDI = fonction,
// RSI = argument; the return value of the function becomes the exit code.
typedef u64 (*ps5v_thread_fn)(u64);

__attribute__((noreturn, used)) static void ps5v_thread_trampoline(ps5v_thread_fn fn, u64 arg) {
    ps5v_thread_exit((i64)fn(arg));
}

static inline i64 ps5v_thread_create(ps5v_thread_fn fn, u64 arg) {
    return ps5v_syscall3(8, (i64)&ps5v_thread_trampoline, (i64)fn, (i64)arg);
}

// Mutex a base de futex (U. Drepper, "Futexes Are Tricky") :
// 0 libre, 1 verrouille, 2 verrouille avec des threads en attente.
typedef struct {
    u32 state;
} ps5v_mutex;

static inline void ps5v_mutex_lock(ps5v_mutex* m) {
    u32 c = 0;
    if (__atomic_compare_exchange_n(&m->state, &c, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
    if (c != 2) c = __atomic_exchange_n(&m->state, 2, __ATOMIC_ACQUIRE);
    while (c != 0) {
        ps5v_futex_wait(&m->state, 2);
        c = __atomic_exchange_n(&m->state, 2, __ATOMIC_ACQUIRE);
    }
}

static inline void ps5v_mutex_unlock(ps5v_mutex* m) {
    if (__atomic_fetch_sub(&m->state, 1, __ATOMIC_RELEASE) != 1) {
        __atomic_store_n(&m->state, 0, __ATOMIC_RELEASE);
        ps5v_futex_wake(&m->state, 1);
    }
}

// Affiche "texte valeur\n".
static inline void ps5v_print_line(const char* text, u64 value) {
    ps5v_puts(text);
    ps5v_print_u64(value);
    ps5v_putchar('\n');
}
