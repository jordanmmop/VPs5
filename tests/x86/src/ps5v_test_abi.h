// ABI de test de PS5 Virtual pour les programmes x86-64 du projet.
// CE N'EST PAS L'ABI DE LA PS5 : c'est une convention minimale inventee pour
// les tests (memes services que les SYSCALL de la machine PVX-1).
//   syscall, numero dans rax, arguments dans rdi, rsi ; resultat dans rax.
//   0 = exit(code)   1 = putchar(c)   2 = puts(chaine terminee par 0)
#pragma once

typedef unsigned long u64;
typedef long i64;

static inline i64 ps5v_syscall1(i64 number, i64 arg) {
    i64 ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(number), "D"(arg) : "rcx", "r11", "memory");
    return ret;
}

__attribute__((noreturn)) static inline void ps5v_exit(i64 code) {
    ps5v_syscall1(0, code);
    __builtin_unreachable();
}
static inline void ps5v_putchar(int c) { ps5v_syscall1(1, c); }
static inline void ps5v_puts(const char* s) { ps5v_syscall1(2, (i64)s); }

static inline void ps5v_print_u64(u64 v) {
    char buf[21];
    int i = 20;
    buf[i] = 0;
    do {
        buf[--i] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    ps5v_puts(&buf[i]);
}

// The compiler may emit calls to these even in freestanding mode.
void* memset(void* dst, int c, u64 n);
void* memcpy(void* dst, const void* src, u64 n);
