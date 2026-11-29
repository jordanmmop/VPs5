// Branches et boucles des shaders PVS, et shaders RDNA 2 (v0.10).
// 1. Programmes PVS avec LOOP / BREAK et IF / ELSE (jeu d'instructions invente).
// 2. Code machine RDNA 2 (gfx1030) de shaders ecrits pour le projet en LLVM IR
//    (tests/rdna/*.ll) et compiles par le backend AMDGPU libre de LLVM : charge
//    par LOAD_RDNA, dessine par DRAW_PROGRAM. Ce ne sont pas des shaders PS5.
// Les pixels relus sont recalcules independamment en Python a partir des
// sources (scripts/x86-test-outputs.py rdna).
#include "ps5v_gpu.h"
#include "rdna_shaders.h"

static u32 words[24576];
static u32 code[400];
static u32 pixels[64 * 48];
static u32 texture_a[29 * 17];
static u32 texture_b[7 * 5];
static u32 palette[16];
static pvg_vertex quad[6];

static u64 fnv_step(u64 h, const void* data, u64 n) {
    const unsigned char* p = (const unsigned char*)data;
    for (u64 i = 0; i < n; ++i) h = (h ^ p[i]) * 0x100000001b3ULL;
    return h;
}
#define FNV_START 0xcbf29ce484222325ULL

static u64 next(u64* s) {
    *s = *s * 6364136223846793005ULL + 1442695040888963407ULL;
    return *s >> 33;
}

static void report(const char* label, i64 v) {
    ps5v_puts(label);
    if (v < 0) {
        ps5v_putchar('-');
        v = -v;
    }
    ps5v_print_u64((u64)v);
    ps5v_putchar('\n');
}
static void report_hash(const char* label, u64 h) {
    ps5v_puts(label);
    ps5v_print_u64(h);
    ps5v_putchar('\n');
}

static void load_rdna(pvg_buffer* b, u32 id, u32 flags, const u32* program, u32 count) {
    pvg_header(b, PVG_LOAD_RDNA, 2 + count);
    pvg_word(b, id);
    pvg_word(b, flags);
    for (u32 i = 0; i < count; ++i) pvg_word(b, program[i]);
}

static u32 f2u(float f) {
    union {
        float f;
        u32 u;
    } c = {f};
    return c.u;
}

// Draws program `id` over the whole 64 x 48 surface `s`, reads it back, prints its hash.
static void draw_and_hash(pvg_buffer* b, const char* label, u32 s, u32 id, const u32 textures[4], const u32 constants[8]) {
    pvg_clear(b, s, 0, 0, 64, 48, 0xFF000000u);
    pvg_draw_program(b, s, id, textures, constants, 6, quad);
    pvg_transfer(b, PVG_DOWNLOAD, s, 0, 0, 64, 48, pixels, 64 * 4);
    const i64 r = pvg_submit(b);
    if (r != 0) {
        report(label, r);
        return;
    }
    report_hash(label, fnv_step(FNV_START, pixels, sizeof(pixels)));
}

void _start(void) {
    pvg_buffer b = {words, 0, 24576};
    u64 s = 0xC0FFEE1234567ULL;
    const pvg_vertex q[6] = {{0, 0, 0xFF3060A0u}, {64 * 16, 0, 0xFF00FF00u}, {0, 48 * 16, 0xFFFF0000u},
                             {64 * 16, 0, 0x80A0C0E0u}, {64 * 16, 48 * 16, 0xFFFFFFFFu}, {0, 48 * 16, 0x00000000u}};
    for (int i = 0; i < 6; ++i) quad[i] = q[i];
    for (u32 i = 0; i < 16; ++i) palette[i] = 0xFF000000u | (i * 16) | ((255 - i * 16) << 8) | ((i * 37 & 255) << 16);
    for (int i = 0; i < 29 * 17; ++i) texture_a[i] = (u32)next(&s);
    for (int i = 0; i < 7 * 5; ++i) texture_b[i] = (u32)next(&s);
    pvg_create(&b, 0, 64, 48);
    pvg_create(&b, 1, 16, 1);
    pvg_create(&b, 2, 29, 17);
    pvg_create(&b, 3, 7, 5);
    pvg_create(&b, 4, 64, 48);
    pvg_transfer(&b, PVG_UPLOAD, 1, 0, 0, 16, 1, palette, 64);
    pvg_transfer(&b, PVG_UPLOAD, 2, 0, 0, 29, 17, texture_a, 29 * 4);
    pvg_transfer(&b, PVG_UPLOAD, 3, 0, 0, 7, 5, texture_b, 7 * 4);
    report("creation : ", pvg_submit(&b));
    const u32 none[4] = {PVG_NO_TEXTURE, PVG_NO_TEXTURE, PVG_NO_TEXTURE, PVG_NO_TEXTURE};
    const u32 zero[8] = {0, 0, 0, 0, 0, 0, 0, 0};

    // 1. PVS : Mandelbrot entier (12 bits de fraction) avec une vraie boucle : au plus
    //    64 iterations, sortie par BREAK des que |z|^2 > 4.
    pvs_program p = {code, 0};
    pvs(&p, PVS_IMUL, 29, 0, PVS_IMM, 160);
    pvs(&p, PVS_IADD, 29, 29, PVS_IMM, (u32)-9400);
    pvs(&p, PVS_IMUL, 30, 1, PVS_IMM, 170);
    pvs(&p, PVS_IADD, 30, 30, PVS_IMM, (u32)-4096);
    pvs(&p, PVS_LOOP, 0, 0, 0, 64);
    pvs(&p, PVS_IMUL, 24, 20, 20, 0);
    pvs(&p, PVS_SAR, 24, 24, PVS_IMM, 12);
    pvs(&p, PVS_IMUL, 25, 21, 21, 0);
    pvs(&p, PVS_SAR, 25, 25, PVS_IMM, 12);
    pvs(&p, PVS_IADD, 27, 24, 25, 0);
    pvs(&p, PVS_ILT, 28, 27, PVS_IMM, 4 << 12);
    pvs(&p, PVS_IEQ, 28, 28, PVS_IMM, 0);
    pvs(&p, PVS_BREAK, 0, 28, 0, 0);
    pvs(&p, PVS_IMUL, 26, 20, 21, 0);
    pvs(&p, PVS_SAR, 26, 26, PVS_IMM, 11);
    pvs(&p, PVS_IADD, 21, 26, 30, 0);
    pvs(&p, PVS_ISUB, 20, 24, 25, 0);
    pvs(&p, PVS_IADD, 20, 20, 29, 0);
    pvs(&p, PVS_IADD, 22, 22, PVS_IMM, 1);
    pvs(&p, PVS_ENDLOOP, 0, 0, 0, 0);
    pvs(&p, PVS_IMUL, 22, 22, PVS_IMM, 0x00030507);
    pvs(&p, PVS_IOR, 22, 22, PVS_IMM, 0xFF000000u);
    pvs(&p, PVS_OUT, 0, 22, 0, 0);
    pvg_load_program(&b, 0, &p);
    draw_and_hash(&b, "PVS mandelbrot (LOOP 64 + BREAK) : ", 0, 0, none, zero);

    // 2. PVS : PGCD par soustractions de deux texels, IF / ELSE dans la boucle.
    p.count = 0;
    pvs(&p, PVS_TEX, 20, 0, 1, 0);
    pvs(&p, PVS_IAND, 20, 20, PVS_IMM, 255);
    pvs(&p, PVS_IADD, 20, 20, PVS_IMM, 1);
    pvs(&p, PVS_TEX, 21, 1, 0, 1);
    pvs(&p, PVS_SHR, 21, 21, PVS_IMM, 8);
    pvs(&p, PVS_IAND, 21, 21, PVS_IMM, 255);
    pvs(&p, PVS_IADD, 21, 21, PVS_IMM, 1);
    pvs(&p, PVS_LOOP, 0, 0, 0, 600);
    pvs(&p, PVS_IEQ, 22, 20, 21, 0);
    pvs(&p, PVS_BREAK, 0, 22, 0, 0);
    pvs(&p, PVS_ULT, 23, 20, 21, 0);
    pvs(&p, PVS_IF, 0, 23, 0, 0);
    pvs(&p, PVS_ISUB, 21, 21, 20, 0);
    pvs(&p, PVS_ELSE, 0, 0, 0, 0);
    pvs(&p, PVS_ISUB, 20, 20, 21, 0);
    pvs(&p, PVS_ENDIF, 0, 0, 0, 0);
    pvs(&p, PVS_IADD, 24, 24, PVS_IMM, 1);
    pvs(&p, PVS_ENDLOOP, 0, 0, 0, 0);
    pvs(&p, PVS_SHL, 24, 24, PVS_IMM, 8);
    pvs(&p, PVS_IOR, 20, 20, 24, 0);
    pvs(&p, PVS_OUT, 0, 20, 0, 0);
    pvg_load_program(&b, 1, &p);
    const u32 tex_ab[4] = {2, 3, PVG_NO_TEXTURE, PVG_NO_TEXTURE};
    draw_and_hash(&b, "PVS pgcd (IF / ELSE dans LOOP) : ", 0, 1, tex_ab, zero);

    // 3. Shaders RDNA 2 compiles par LLVM (rdna_shaders.h).
    load_rdna(&b, 2, rdna_pattern_flags, rdna_pattern, sizeof(rdna_pattern) / 4);
    load_rdna(&b, 3, rdna_branches_flags, rdna_branches, sizeof(rdna_branches) / 4);
    load_rdna(&b, 4, rdna_mandelbrot_int_flags, rdna_mandelbrot_int, sizeof(rdna_mandelbrot_int) / 4);
    load_rdna(&b, 5, rdna_mandelbrot_float_flags, rdna_mandelbrot_float, sizeof(rdna_mandelbrot_float) / 4);
    load_rdna(&b, 6, rdna_gcd_flags, rdna_gcd, sizeof(rdna_gcd) / 4);
    load_rdna(&b, 7, rdna_blur_flags, rdna_blur, sizeof(rdna_blur) / 4);
    load_rdna(&b, 8, rdna_shading_flags, rdna_shading, sizeof(rdna_shading) / 4);
    report("chargement RDNA 2 : ", pvg_submit(&b));
    const u32 k_pattern[8] = {37, 91, 0x00F0F0F0u, 0, 0, 0, 0, 0};
    draw_and_hash(&b, "RDNA pattern : ", 4, 2, none, k_pattern);
    const u32 k_branches[8] = {0x9E3779B1u, 0x12345678u, 0x01000000u, 0xDEADBEEFu, 41, 0, 0, 0};
    draw_and_hash(&b, "RDNA branches : ", 4, 3, none, k_branches);
    const u32 k_mandel[8] = {128, (u32)-9011, 128, (u32)-4096, 48, 0, 0, 0};
    draw_and_hash(&b, "RDNA mandelbrot_int : ", 4, 4, none, k_mandel);
    const u32 tex_palette[4] = {1, PVG_NO_TEXTURE, PVG_NO_TEXTURE, PVG_NO_TEXTURE};
    const u32 k_mandelf[8] = {f2u(0.047f), f2u(-2.2f), f2u(0.0625f), f2u(-1.2f), 40, 0, 0, 0};
    draw_and_hash(&b, "RDNA mandelbrot_float : ", 4, 5, tex_palette, k_mandelf);
    draw_and_hash(&b, "RDNA gcd : ", 4, 6, tex_ab, zero);
    const u32 tex_blur[4] = {1, 2, 3, PVG_NO_TEXTURE};
    const u32 k_blur[8] = {2, 29, 17, 0, 0, 0, 0, 0};
    draw_and_hash(&b, "RDNA blur : ", 4, 7, tex_blur, k_blur);
    // shading lit la couleur interpolee : compare a Vulkan par le processeur de commandes, pas relu.
    const u32 k_shading[8] = {f2u(0.3f), 0, 0, 0, 0, 0, 0, 0};
    pvg_draw_program(&b, 4, 8, none, k_shading, 6, quad);
    pvg_present(&b, 4);
    report("RDNA shading (non relu) : ", pvg_submit(&b));

    // 4. Animation : agrandissement de l'ensemble de Mandelbrot flottant, 24 images presentees.
    float scale = 0.047f;
    u64 h = FNV_START;
    i64 frames = 0;
    for (int f = 0; f < 24; ++f) {
        const float half_w = 32.0f * scale;
        const float half_h = 24.0f * scale;
        const float ox = -0.7436f - half_w;
        const float oy = 0.1318f - half_h;
        const u32 k[8] = {f2u(scale), f2u(ox), f2u(scale), f2u(oy), 40, 0, 0, 0};
        pvg_draw_program(&b, 4, 5, tex_palette, k, 6, quad);
        pvg_present(&b, 4);
        pvg_transfer(&b, PVG_DOWNLOAD, 4, 0, 0, 64, 48, pixels, 64 * 4);
        frames += pvg_submit(&b) == 0;
        h = fnv_step(h, pixels, sizeof(pixels));
        scale = scale * 0.85f;
    }
    report("images presentees : ", frames);
    report_hash("animation (24 images 64x48) : ", h);

    // 5. Refus explicites.
    static const u32 mbcnt[2] = {0xD7650001u, 0x00010080u};  // v_mbcnt_lo_u32_b32 : depend de la voie
    load_rdna(&b, 9, 0, mbcnt, 2);
    report("instruction hors du sous-ensemble : ", pvg_submit(&b));
    static const u32 jump[1] = {0xBF820010u};  // s_branch hors du programme
    load_rdna(&b, 9, 0, jump, 1);
    report("branchement hors du programme : ", pvg_submit(&b));
    load_rdna(&b, 9, 0x2, rdna_pattern, sizeof(rdna_pattern) / 4);
    report("options inconnues : ", pvg_submit(&b));
    ps5v_exit(0);
}
