// Memoire dynamique et horloge (ABI de test v2) : map / unmap / protect / clock.
#include "ps5v_system.h"

static const u64 sizes[4] = {4096, 3 * 4096 + 100, 1 << 20, 16 << 20};

void _start(void) {
    // 1. Plusieurs regions : une ecriture par page, puis relecture.
    u64* regions[4];
    u64 total = 0;
    for (int r = 0; r < 4; ++r) {
        u64* p = (u64*)ps5v_map(sizes[r], PS5V_PROT_READ | PS5V_PROT_WRITE);
        if ((i64)p < 0) {
            ps5v_puts("map refuse\n");
            ps5v_exit(1);
        }
        regions[r] = p;
        const u64 words = sizes[r] / 8;
        for (u64 i = 0; i < words; i += 512) p[i] = i + (u64)r;
        for (u64 i = 0; i < words; i += 512) total += p[i];
    }
    ps5v_print_line("somme des pages : ", total);

    // 2. La memoire neuve est a zero.
    u64 nonzero = 0;
    for (u64 i = 1; i < 512; ++i) nonzero += regions[2][i] != 0;
    ps5v_print_line("octets non nuls dans une page neuve : ", nonzero);

    // 3. Liberation puis nouvelle reservation : la plage est reutilisee.
    void* old = regions[1];
    ps5v_print_line("unmap : ", (u64)ps5v_unmap(regions[1], sizes[1]));
    void* again = ps5v_map(sizes[1], PS5V_PROT_READ | PS5V_PROT_WRITE);
    ps5v_print_line("adresse reutilisee : ", again == old);

    // 4. Erreurs explicites (codes negatifs).
    ps5v_print_line("unmap partiel refuse : ", (u64)-ps5v_unmap((char*)regions[3] + 4096, 4096));
    ps5v_print_line("map de taille nulle refuse : ", (u64)-(i64)ps5v_map(0, PS5V_PROT_READ));
    ps5v_print_line("map trop grand refuse : ", (u64)-(i64)ps5v_map(1ULL << 40, PS5V_PROT_READ));

    // 5. Protection en lecture seule : la valeur reste lisible.
    regions[0][0] = 1234;
    ps5v_print_line("protect : ", (u64)ps5v_protect(regions[0], 4096, PS5V_PROT_READ));
    ps5v_print_line("valeur relue : ", regions[0][0]);

    // 6. Horloge monotone.
    const u64 t1 = ps5v_clock_ns();
    volatile u64 spin = 0;
    for (int i = 0; i < 10000; ++i) spin += (u64)i;
    const u64 t2 = ps5v_clock_ns();
    ps5v_print_line("horloge croissante : ", t2 > t1);
    ps5v_exit(0);
}
