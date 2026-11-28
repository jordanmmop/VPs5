// Shaders de pixels experimentaux (v0.9) : le programme ecrit des programmes
// PVS (jeu d'instructions INVENTE pour le projet, src/gpu/ShaderIsa.h), les
// charge (LOAD_PROGRAM), dessine avec (DRAW_PROGRAM), lit des textures,
// presente des images (PRESENT) et imprime une empreinte des pixels relus.
// Les parties entieres sont recalculees independamment en Python
// (scripts/x86-test-outputs.py shaders) ; la partie flottante n'est pas relue :
// le processeur de commandes la compare a Vulkan avec un ecart mesure.
#include "ps5v_gpu.h"

static u32 words[16384];
static u32 code[600];
static u32 pixels[160 * 120];
static u32 texture[13 * 7];
static u32 palette[16];
static pvg_vertex vertices[3 * 16];

static u64 next(u64* s) {
    *s = *s * 6364136223846793005ULL + 1442695040888963407ULL;
    return *s >> 33;
}

static u64 fnv_step(u64 h, const void* data, u64 n) {
    const unsigned char* p = (const unsigned char*)data;
    for (u64 i = 0; i < n; ++i) h = (h ^ p[i]) * 0x100000001b3ULL;
    return h;
}
#define FNV_START 0xcbf29ce484222325ULL

static void report(const char* label, i64 code_) {
    ps5v_puts(label);
    if (code_ < 0) {
        ps5v_putchar('-');
        code_ = -code_;
    }
    ps5v_print_u64((u64)code_);
    ps5v_putchar('\n');
}

static void report_hash(const char* label, u64 h) {
    ps5v_puts(label);
    ps5v_print_u64(h);
    ps5v_putchar('\n');
}

// Deux triangles qui couvrent toute la surface w x h (couleurs a, b) si full,
// puis `extra` triangles quelconques autour de la surface ; renvoie le nombre de sommets.
static u32 cover(u64* s, int w, int h, u32 a, u32 b, int extra, int full) {
    u32 n = 0;
    if (full) {
        const pvg_vertex q[6] = {{0, 0, a}, {w * 16, 0, a}, {0, h * 16, a}, {w * 16, 0, b}, {w * 16, h * 16, b}, {0, h * 16, b}};
        for (int i = 0; i < 6; ++i) vertices[i] = q[i];
        n = 6;
    }
    for (int t = 0; t < extra; ++t) {
        const u32 c = (u32)next(s) | 0xFF000000u;
        for (int k = 0; k < 3; ++k) {
            vertices[n].x = (int)(next(s) % (u64)((w + 20) * 16)) - 160;
            vertices[n].y = (int)(next(s) % (u64)((h + 20) * 16)) - 160;
            vertices[n].rgba = c;
            ++n;
        }
    }
    return n;
}

void _start(void) {
    pvg_buffer b = {words, 0, 16384};
    u64 s = 0x5EED5EED12345678ULL;
    const u32 none[4] = {PVG_NO_TEXTURE, PVG_NO_TEXTURE, PVG_NO_TEXTURE, PVG_NO_TEXTURE};

    // 1. Motif entier : ((x * c0) ^ (y * c1)) >> 3, masque, + index du triangle et
    //    couleur du premier sommet.
    pvs_program p = {code, 0};
    pvs(&p, PVS_IMUL, 20, 0, 10, 0);
    pvs(&p, PVS_IMUL, 21, 1, 11, 0);
    pvs(&p, PVS_IXOR, 22, 20, 21, 0);
    pvs(&p, PVS_SHR, 22, 22, PVS_IMM, 3);
    pvs(&p, PVS_IAND, 22, 22, 12, 0);
    pvs(&p, PVS_SHL, 23, 2, PVS_IMM, 20);
    pvs(&p, PVS_IXOR, 22, 22, 23, 0);
    pvs(&p, PVS_IXOR, 22, 22, 3, 0);
    pvs(&p, PVS_OUT, 0, 22, 0, 0);
    pvg_create(&b, 0, 128, 96);
    pvg_load_program(&b, 0, &p);
    const u32 k1[8] = {37, 91, 0x00F0F0F0, 0, 0, 0, 0, 0};
    u32 n = cover(&s, 128, 96, 0xFF102030, 0xFF405060, 10, 1);
    pvg_draw_program(&b, 0, 0, none, k1, n, vertices);
    pvg_transfer(&b, PVG_DOWNLOAD, 0, 0, 0, 128, 96, pixels, 128 * 4);
    report("soumission 1 : ", pvg_submit(&b));
    report_hash("motif entier (128x96) : ", fnv_step(FNV_START, pixels, 128 * 96 * 4));

    // 2. Textures avec repetition : texture 13x7 lue en (3x + c0, (y ^ x) << 1)
    //    (c0 proche de 2^32 : l'adresse deborde), surface 0 lue en (y, x).
    for (int i = 0; i < 13 * 7; ++i) texture[i] = (u32)next(&s);
    pvg_create(&b, 1, 13, 7);
    pvg_transfer(&b, PVG_UPLOAD, 1, 0, 0, 13, 7, texture, 13 * 4);
    pvg_create(&b, 2, 160, 120);
    pvg_clear(&b, 2, 0, 0, 160, 120, 0xFF000000u);
    p.count = 0;
    pvs(&p, PVS_IMUL, 20, 0, PVS_IMM, 3);
    pvs(&p, PVS_IADD, 20, 20, 10, 0);
    pvs(&p, PVS_IXOR, 21, 1, 0, 0);
    pvs(&p, PVS_SHL, 21, 21, PVS_IMM, 1);
    pvs(&p, PVS_TEX, 22, 20, 21, 0);
    pvs(&p, PVS_TEX, 23, 1, 0, 1);
    pvs(&p, PVS_ULT, 24, 0, 1, 0);
    pvs(&p, PVS_SEL, 25, 24, 22, 23);
    pvs(&p, PVS_OUT, 0, 25, 0, 0);
    pvg_load_program(&b, 1, &p);
    const u32 t2[4] = {1, 0, PVG_NO_TEXTURE, PVG_NO_TEXTURE};
    const u32 k2[8] = {0xFFFFFFF0u, 0, 0, 0, 0, 0, 0, 0};
    n = cover(&s, 160, 120, 0, 0, 0, 1);
    pvg_draw_program(&b, 2, 1, t2, k2, n, vertices);
    pvg_transfer(&b, PVG_DOWNLOAD, 2, 0, 0, 160, 120, pixels, 160 * 4);
    report("soumission 2 : ", pvg_submit(&b));
    report_hash("textures (160x120) : ", fnv_step(FNV_START, pixels, 160 * 120 * 4));

    // 3. DISCARD : des triangles ne remplacent que les pixels ou (x ^ y) & 4 vaut 0.
    p.count = 0;
    pvs(&p, PVS_IXOR, 20, 0, 1, 0);
    pvs(&p, PVS_IAND, 20, 20, PVS_IMM, 4);
    pvs(&p, PVS_DISCARD, 0, 20, 0, 0);
    pvs(&p, PVS_IAND, 21, 3, PVS_IMM, 0x00FFFFFF);
    pvs(&p, PVS_IOR, 21, 21, PVS_IMM, 0x80000000u);
    pvs(&p, PVS_OUT, 0, 21, 0, 0);
    pvg_load_program(&b, 2, &p);
    n = cover(&s, 160, 120, 0, 0, 12, 0);  // 12 triangles quelconques
    pvg_draw_program(&b, 2, 2, none, k1, n, vertices);
    pvg_transfer(&b, PVG_DOWNLOAD, 2, 0, 0, 160, 120, pixels, 160 * 4);
    report("soumission 3 : ", pvg_submit(&b));
    report_hash("discard (160x120) : ", fnv_step(FNV_START, pixels, 160 * 120 * 4));

    // 4. Ensemble de Mandelbrot en virgule fixe (12 bits de fraction), 20
    //    iterations deroulees par REP ; couleur lue dans une palette 16x1.
    for (u32 i = 0; i < 16; ++i) palette[i] = 0xFF000000u | (i * 16) | ((255 - i * 16) << 8) | ((i * 37 & 255) << 16);
    pvg_create(&b, 3, 96, 64);
    pvg_create(&b, 6, 16, 1);
    pvg_transfer(&b, PVG_UPLOAD, 6, 0, 0, 16, 1, palette, 64);
    p.count = 0;
    pvs(&p, PVS_IMUL, 29, 0, 10, 0);  // cr = x * c0 + c1
    pvs(&p, PVS_IADD, 29, 29, 11, 0);
    pvs(&p, PVS_IMUL, 30, 1, 12, 0);  // ci = y * c2 + c3
    pvs(&p, PVS_IADD, 30, 30, 13, 0);
    pvs(&p, PVS_REP, 0, 0, 0, 20);
    pvs(&p, PVS_IMUL, 24, 20, 20, 0);
    pvs(&p, PVS_SAR, 24, 24, PVS_IMM, 12);  // zr^2
    pvs(&p, PVS_IMUL, 25, 21, 21, 0);
    pvs(&p, PVS_SAR, 25, 25, PVS_IMM, 12);  // zi^2
    pvs(&p, PVS_IMUL, 26, 20, 21, 0);
    pvs(&p, PVS_SAR, 26, 26, PVS_IMM, 11);  // 2 zr zi
    pvs(&p, PVS_IADD, 21, 26, 30, 0);
    pvs(&p, PVS_ISUB, 20, 24, 25, 0);
    pvs(&p, PVS_IADD, 20, 20, 29, 0);
    pvs(&p, PVS_IADD, 27, 24, 25, 0);
    pvs(&p, PVS_ILT, 28, 14, 27, 0);  // 4 < |z|^2 : sorti
    pvs(&p, PVS_IOR, 23, 23, 28, 0);
    pvs(&p, PVS_IXOR, 28, 23, PVS_IMM, 1);
    pvs(&p, PVS_IADD, 22, 22, 28, 0);  // iterations avant la sortie
    pvs(&p, PVS_ENDREP, 0, 0, 0, 0);
    pvs(&p, PVS_TEX, 24, 22, 31, 0);
    pvs(&p, PVS_OUT, 0, 24, 0, 0);
    pvg_load_program(&b, 3, &p);
    const u32 t4[4] = {6, PVG_NO_TEXTURE, PVG_NO_TEXTURE, PVG_NO_TEXTURE};
    const u32 k4[8] = {128, (u32)-9011, 128, (u32)-4096, 4 << 12, 0, 0, 0};
    n = cover(&s, 96, 64, 0, 0, 0, 1);
    pvg_draw_program(&b, 3, 3, t4, k4, n, vertices);
    pvg_transfer(&b, PVG_DOWNLOAD, 3, 0, 0, 96, 64, pixels, 96 * 4);
    report("soumission 4 : ", pvg_submit(&b));
    report_hash("mandelbrot (96x64, 20 iterations) : ", fnv_step(FNV_START, pixels, 96 * 64 * 4));

    // 5. Programme flottant (couleurs interpolees, racine, division) : pas relu,
    //    compare a Vulkan par le processeur de commandes (ecart mesure).
    p.count = 0;
    pvs(&p, PVS_FMUL, 20, 4, 4, 0);
    pvs(&p, PVS_FSQRT, 21, 5, 0, 0);
    pvs(&p, PVS_FDIV, 22, 9, PVS_IMM, 0x42800000u);  // (y + 0.5) / 64
    pvs(&p, PVS_FMUL, 23, 6, 7, 0);
    pvs(&p, PVS_FADD, 22, 22, 23, 0);
    pvs(&p, PVS_MOVI, 23, 0, 0, 0x3F800000u);
    pvs(&p, PVS_OUTF, 0, 20, 0, 0);
    pvg_create(&b, 4, 64, 64);
    pvg_load_program(&b, 4, &p);
    n = cover(&s, 64, 64, 0xFF0000FF, 0xFFFF8000, 0, 1);
    vertices[2].rgba = 0xFF00FF00;
    vertices[4].rgba = 0x80FFFFFF;
    pvg_draw_program(&b, 4, 4, none, k1, n, vertices);
    pvg_present(&b, 4);
    report("soumission 5 (flottant, non relu) : ", pvg_submit(&b));

    // 6. Animation : 48 images 64x48, constante c0 = numero d'image, chaque image
    //    presentee (PRESENT) puis relue.
    p.count = 0;
    pvs(&p, PVS_IADD, 20, 0, 10, 0);  // x + t
    pvs(&p, PVS_SHL, 21, 10, PVS_IMM, 1);
    pvs(&p, PVS_ISUB, 21, 1, 21, 0);  // y - 2t
    pvs(&p, PVS_IXOR, 22, 20, 21, 0);
    pvs(&p, PVS_SHR, 22, 22, PVS_IMM, 2);
    pvs(&p, PVS_IADD, 22, 22, 2, 0);
    pvs(&p, PVS_TEX, 23, 22, 31, 0);
    pvs(&p, PVS_OUT, 0, 23, 0, 0);
    pvg_create(&b, 5, 64, 48);
    pvg_load_program(&b, 5, &p);
    report("soumission 6 : ", pvg_submit(&b));
    u64 h = FNV_START;
    i64 frames = 0;
    for (u32 f = 0; f < 48; ++f) {
        const u32 k6[8] = {f, 0, 0, 0, 0, 0, 0, 0};
        n = cover(&s, 64, 48, 0, 0, 0, 1);
        pvg_draw_program(&b, 5, 5, t4, k6, n, vertices);
        pvg_present(&b, 5);
        pvg_transfer(&b, PVG_DOWNLOAD, 5, 0, 0, 64, 48, pixels, 64 * 4);
        frames += pvg_submit(&b) == 0;
        h = fnv_step(h, pixels, 64 * 48 * 4);
    }
    report("images presentees : ", frames);
    report_hash("animation (48 images 64x48) : ", h);

    // 7. Refus explicites.
    pvg_draw_program(&b, 5, 9, none, k1, 6, vertices);
    report("programme non charge : ", pvg_submit(&b));
    const u32 loop[4] = {5, PVG_NO_TEXTURE, PVG_NO_TEXTURE, PVG_NO_TEXTURE};
    pvg_draw_program(&b, 5, 5, loop, k1, 6, vertices);
    report("texture = destination : ", pvg_submit(&b));
    p.count = 0;
    pvs(&p, PVS_REP, 0, 0, 0, 65);
    pvs(&p, PVS_ENDREP, 0, 0, 0, 0);
    pvg_load_program(&b, 7, &p);
    report("programme invalide : ", pvg_submit(&b));
    pvg_present(&b, 15);
    report("presentation sans surface : ", pvg_submit(&b));
    ps5v_exit(0);
}
