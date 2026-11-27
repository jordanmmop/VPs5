// Commandes graphiques (v0.8) : le programme ecrit des commandes PVG (effacer,
// copier, televerser, dessiner des triangles, relire) dans un tampon et les
// soumet ; il relit les surfaces et imprime une empreinte de leurs pixels.
// Les scenes viennent d'un generateur entier : la sortie est recalculee
// independamment en Python (scripts/x86-test-outputs.py gpu).
#include "ps5v_gpu.h"

static u32 words[16384];
static pvg_vertex vertices[3 * 400];
static u32 pixels[320 * 256];
static u32 checker[32 * 32];
static u64 thread_hash[2];

static u64 next(u64* s) {
    *s = *s * 6364136223846793005ULL + 1442695040888963407ULL;
    return *s >> 33;
}

// Coordonnee en 1/16 de pixel dans [lo, hi) pixels ; un tiers au centre d'un
// pixel, un tiers sur un coin, le reste quelconque.
static int coord(u64* s, int lo, int hi) {
    int c = lo * 16 + (int)(next(s) % (u64)((hi - lo) * 16));
    const u64 k = next(s) % 3;
    if (k == 0) c = (c >> 4) * 16 + 8;
    if (k == 1) c = (c >> 4) * 16;
    return c;
}

static u32 colour(u64* s) {
    const u32 r = (u32)(next(s) & 255);
    const u32 g = (u32)(next(s) & 255);
    const u32 b = (u32)(next(s) & 255);
    return pvg_rgba(r, g, b, 255);
}

static u64 fnv(const void* data, u64 n) {
    const unsigned char* p = (const unsigned char*)data;
    u64 h = 0xcbf29ce484222325ULL;
    for (u64 i = 0; i < n; ++i) h = (h ^ p[i]) * 0x100000001b3ULL;
    return h;
}

static void report(const char* label, i64 code) {
    ps5v_puts(label);
    if (code < 0) {
        ps5v_putchar('-');
        code = -code;
    }
    ps5v_print_u64((u64)code);
    ps5v_putchar('\n');
}

static void report_hash(const char* label, u64 h) {
    ps5v_puts(label);
    ps5v_print_u64(h);
    ps5v_putchar('\n');
}

// Deux threads dessinent chacun dans leur surface et soumettent en meme temps.
static u32 thread_words[2][2048];
static pvg_vertex thread_vertices[2][3 * 60];
static u32 thread_pixels[2][64 * 64];

static u64 painter(u64 index) {
    pvg_buffer b = {thread_words[index], 0, 2048};
    u64 s = 1000 + index;
    const u32 id = 3 + (u32)index;
    pvg_create(&b, id, 64, 64);
    pvg_clear(&b, id, 0, 0, 64, 64, pvg_rgba(0, 0, 0, 255));
    for (int i = 0; i < 3 * 60; ++i) {
        const int x = coord(&s, -8, 72);
        const int y = coord(&s, -8, 72);
        thread_vertices[index][i].x = x;
        thread_vertices[index][i].y = y;
        thread_vertices[index][i].rgba = colour(&s);
    }
    pvg_draw(&b, id, PVG_FLAT, 3 * 60, thread_vertices[index]);
    pvg_transfer(&b, PVG_DOWNLOAD, id, 0, 0, 64, 64, thread_pixels[index], 64 * 4);
    if (pvg_submit(&b) != 0) return 1;
    thread_hash[index] = fnv(thread_pixels[index], sizeof(thread_pixels[index]));
    return 0;
}

void _start(void) {
    pvg_buffer b = {words, 0, 16384};
    u64 s = 0x9E3779B97F4A7C15ULL;

    // 1. Triangles en aplat, damier televerse, copie, relecture.
    pvg_create(&b, 0, 256, 256);
    pvg_clear(&b, 0, 0, 0, 256, 256, pvg_rgba(16, 24, 48, 255));
    for (int i = 0; i < 3 * 200; ++i) {
        const int x = coord(&s, -32, 288);
        const int y = coord(&s, -32, 288);
        vertices[i].x = x;
        vertices[i].y = y;
        vertices[i].rgba = colour(&s);
    }
    pvg_draw(&b, 0, PVG_FLAT, 3 * 200, vertices);
    for (int y = 0; y < 32; ++y) {
        for (int x = 0; x < 32; ++x) checker[y * 32 + x] = ((x / 4 + y / 4) & 1) ? pvg_rgba(240, 240, 240, 255) : pvg_rgba(40, 40, 40, 255);
    }
    pvg_transfer(&b, PVG_UPLOAD, 0, 8, 8, 32, 32, checker, 32 * 4);
    pvg_copy(&b, 0, 8, 8, 64, 64, 0, 180, 180);
    pvg_transfer(&b, PVG_DOWNLOAD, 0, 0, 0, 256, 256, pixels, 256 * 4);
    report("soumission 1 : ", pvg_submit(&b));
    report_hash("scene (256x256, 200 triangles) : ", fnv(pixels, 256 * 256 * 4));

    // 2. Maillage : les triangles partagent leurs aretes (regle haut-gauche).
    const int cols = 16, rows = 9, cell = 20 * 16;
    static int gx[17 * 10], gy[17 * 10];
    for (int y = 0; y <= rows; ++y) {
        for (int x = 0; x <= cols; ++x) {
            const int inner = x > 0 && x < cols && y > 0 && y < rows;
            int jx = 0, jy = 0;
            if (inner) {
                jx = (int)(next(&s) % 161) - 80;
                jy = (int)(next(&s) % 161) - 80;
            }
            gx[y * (cols + 1) + x] = x * cell + jx;
            gy[y * (cols + 1) + x] = y * cell + jy;
        }
    }
    int n = 0;
    for (int y = 0; y < rows; ++y) {
        for (int x = 0; x < cols; ++x) {
            const int a = y * (cols + 1) + x, bb = a + 1, c = a + cols + 2, d = a + cols + 1;
            const int tri[2][3] = {{a, bb, ((x + y) & 1) ? c : d}, {((x + y) & 1) ? a : bb, c, d}};
            for (int t = 0; t < 2; ++t) {
                const u32 col = colour(&s);
                for (int k = 0; k < 3; ++k) {
                    vertices[n].x = gx[tri[t][k]];
                    vertices[n].y = gy[tri[t][k]];
                    vertices[n].rgba = col;
                    ++n;
                }
            }
        }
    }
    pvg_create(&b, 1, 320, 180);
    pvg_clear(&b, 1, 0, 0, 320, 180, pvg_rgba(0, 0, 0, 255));
    pvg_draw(&b, 1, PVG_FLAT, (u32)n, vertices);
    pvg_transfer(&b, PVG_DOWNLOAD, 1, 0, 0, 320, 180, pixels, 320 * 4);
    report("soumission 2 : ", pvg_submit(&b));
    report_hash("maillage (320x180, 288 triangles) : ", fnv(pixels, 320 * 180 * 4));

    // 3. Degrade (couleurs interpolees) : compare par le processeur de commandes,
    // pas relu ici (les GPU peuvent differer d'un pas d'arrondi).
    static const pvg_vertex quad[6] = {
        {0, 0, 0xFF0000FF}, {128 * 16, 0, 0xFF00FF00}, {128 * 16, 128 * 16, 0xFFFF0000},
        {0, 0, 0xFF0000FF}, {128 * 16, 128 * 16, 0xFFFF0000}, {0, 128 * 16, 0xFFFFFFFF},
    };
    pvg_create(&b, 2, 128, 128);
    pvg_draw(&b, 2, PVG_SMOOTH, 6, quad);
    report("soumission 3 (degrade 128x128) : ", pvg_submit(&b));

    // 4. Deux threads soumettent en parallele.
    const i64 t1 = ps5v_thread_create(painter, 0);
    const i64 t2 = ps5v_thread_create(painter, 1);
    const i64 r1 = ps5v_thread_join(t1);
    const i64 r2 = ps5v_thread_join(t2);
    report("threads : ", r1 + r2);
    report_hash("surface 3 (thread 1) : ", thread_hash[0]);
    report_hash("surface 4 (thread 2) : ", thread_hash[1]);

    // 5. Refus explicites.
    words[0] = 0x42000000;  // opcode inconnu
    report("paquet inconnu : ", pvg_submit_raw(words, 4));
    report("adresse invalide : ", pvg_submit_raw((const void*)0x10, 4));
    pvg_create(&b, 0, 8, 8);  // deja creee
    report("surface deja creee : ", pvg_submit(&b));
    ps5v_exit(0);
}
