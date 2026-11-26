// Chemins d'erreur de l'ABI de test v2 : chaque appel invalide renvoie un code
// negatif precis ; un numero d'appel inconnu arrete le programme (faute explicite).
#include "ps5v_system.h"

static u32 word = 7;

static u64 quick(u64 value) { return value * 2; }

void _start(void) {
    ps5v_print_line("thread_id : ", (u64)ps5v_thread_id());
    ps5v_print_line("core_count >= 1 : ", ps5v_core_count() >= 1);
    ps5v_print_line("join de soi-meme : ", (u64)-ps5v_thread_join(ps5v_thread_id()));
    ps5v_print_line("join d'un thread inexistant : ", (u64)-ps5v_thread_join(999));
    ps5v_print_line("futex_wait non aligne : ", (u64)-ps5v_futex_wait((u32*)((char*)&word + 1), 7));
    ps5v_print_line("futex_wait valeur differente : ", (u64)-ps5v_futex_wait(&word, 8));
    ps5v_print_line("futex_wake sans attente : ", (u64)ps5v_futex_wake(&word, 10));
    ps5v_print_line("set_fs_base hors espace : ", (u64)-ps5v_set_fs_base((void*)(1ULL << 50)));
    ps5v_print_line("protect hors region : ", (u64)-ps5v_protect((void*)0x10000, 4096, PS5V_PROT_READ));
    ps5v_print_line("map droits invalides : ", (u64)-(i64)ps5v_map(4096, 8));
    const i64 id = ps5v_thread_create(quick, 21);
    ps5v_print_line("join d'un thread : ", (u64)ps5v_thread_join(id));
    ps5v_print_line("second join du meme thread : ", (u64)ps5v_thread_join(id));
    ps5v_puts("appel inconnu :\n");
    ps5v_syscall3(99, 0, 0, 0);
    ps5v_puts("jamais affiche\n");
    ps5v_exit(1);
}
