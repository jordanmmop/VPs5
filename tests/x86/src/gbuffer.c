// Cibles multiples, profondeur ecrite par le shader et elimination des faces (v0.14) :
// des parallelepipedes fermes (12 triangles chacun, demi-aretes entieres en milliemes,
// orientation directe), certains grands et proches (ils traversent le plan proche et
// sortent de la bande de garde), dessines avec DRAW_RDNA_MRT : un G-buffer (3 cibles
// et mrtz, test de profondeur apres le shader ; profondeurs hors de [0, 1] et NaN
// sur les boites d'alpha 0,5), 8 cibles, une cible sans profondeur
// (bande de garde) avec les faces arriere eliminees puis, de facon equivalente, les
// faces avant dans le sens horaire ; puis 5 refus. Shaders du projet compiles par
// LLVM (tests/rdna/gfx_vs_transform.ll, gfx_ps_gbuffer.ll, gfx_ps_mrt8.ll,
// gfx_ps_colour.ll), pas des shaders PS5. Les images, les profondeurs et les comptes
// de decoupage sont recalcules independamment en Python
// (scripts/x86-test-outputs.py gbuffer).
#include "ps5v_gpu.h"
#include "rdna_graphics.h"

enum { W = 64, H = 48, BOXES = 12, N = 8 * BOXES, IDX = 36 * BOXES, INDEX_BYTES = 1024 };
static u32 words[16384];
static float vb[N * 12];
static float matrix[16];
static unsigned char indices[INDEX_BYTES];
static u32 readback[9][W * H];
static const u32 kTargets[8] = {0, 6, 7, 8, 9, 10, 11, 12};  // surfaces of the targets 0 to 7
static const u32 kNone[8] = {PVG_NO_BUFFER, PVG_NO_BUFFER, PVG_NO_BUFFER, PVG_NO_BUFFER,
                             PVG_NO_BUFFER, PVG_NO_BUFFER, PVG_NO_BUFFER, PVG_NO_BUFFER};

static u64 fnv_step(u64 h, const void* p0, u64 n) {
    const unsigned char* p = (const unsigned char*)p0;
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

static void load(pvg_buffer* b, u32 opcode, u32 id, u32 flags, const u32* code, u32 count) {
    pvg_header(b, opcode, 2 + count);
    pvg_word(b, id);
    pvg_word(b, flags);
    for (u32 i = 0; i < count; ++i) pvg_word(b, code[i]);
}

static float milli(i64 v) { return (float)v / 1000.0f; }

static void vertex(int k, i64 x, i64 y, i64 z, float alpha, u64* s) {
    volatile float* p = vb + 12 * k;  // separate stores (the interpreter has no vmovlps)
    p[0] = milli(x);
    p[1] = milli(y);
    p[2] = milli(z);
    p[3] = 1.0f;
    for (int c = 0; c < 3; ++c) p[4 + c] = (float)(int)(next(s) % 256) / 255.0f;
    p[7] = alpha;
    p[8] = (float)(int)(next(s) % 1024) / 1024.0f;
    p[9] = (float)(int)(next(s) % 1024) / 1024.0f;
    p[10] = 0.0f;
    p[11] = 0.0f;
}

// DRAW_RDNA_MRT (31 words): targets 0..7, depth, vertex shader 0, pixel shader `ps`, the 16-bit index list of
// surface 5 from byte 0, vertex pool = surface 1, matrix = surface 2.
static void draw_mrt(pvg_buffer* b, const u32 targets[8], u32 depthSurface, u32 ps, u32 state) {
    pvg_header(b, PVG_DRAW_RDNA_MRT, 31);
    for (int k = 0; k < 8; ++k) pvg_word(b, targets[k]);
    pvg_word(b, depthSurface);
    pvg_word(b, 0);
    pvg_word(b, ps);
    pvg_word(b, IDX);
    pvg_word(b, 5);
    pvg_word(b, 0);
    pvg_word(b, state);
    pvg_word(b, 1);
    pvg_word(b, 2);
    for (int k = 0; k < 6; ++k) pvg_word(b, PVG_NO_BUFFER);
    for (int k = 0; k < 8; ++k) pvg_word(b, 0);
}

// Clears the targets (surfaces of kTargets, or PVG_NO_BUFFER) and the depth surface, draws, reads back the bound
// targets then the depth (if any): one hash over all of them, in that order. (A list rather than a bit mask: the
// interpreter has no bt.)
static void scene(pvg_buffer* b, const char* label, const u32 targets[8], u32 depthSurface, u32 ps, u32 state) {
    for (int k = 0; k < 8; ++k) {
        if (targets[k] != PVG_NO_BUFFER) pvg_clear(b, targets[k], 0, 0, W, H, 0xFF302010u);
    }
    if (depthSurface != PVG_NO_BUFFER) pvg_clear(b, depthSurface, 0, 0, W, H, 0x3F800000u);  // depth 1.0
    draw_mrt(b, targets, depthSurface, ps, state);
    int n = 0;
    for (int k = 0; k < 8; ++k) {
        if (targets[k] != PVG_NO_BUFFER) pvg_transfer(b, PVG_DOWNLOAD, targets[k], 0, 0, W, H, readback[n++], W * 4);
    }
    if (depthSurface != PVG_NO_BUFFER) pvg_transfer(b, PVG_DOWNLOAD, depthSurface, 0, 0, W, H, readback[n++], W * 4);
    const i64 r = pvg_submit(b);
    if (r != 0) {
        report(label, r);
        return;
    }
    u64 h = FNV_START;
    for (int k = 0; k < n; ++k) h = fnv_step(h, readback[k], sizeof(readback[k]));
    report_hash(label, h);
}

static void refused(pvg_buffer* b, const char* label, const u32 targets[8], u32 ps, u32 state) {
    draw_mrt(b, targets, PVG_NO_BUFFER, ps, state);
    report(label, pvg_submit(b));
}

void _start(void) {
    pvg_buffer b = {words, 0, 16384};
    u64 s = 0x6B0FFE12C0BEULL;
    // Parallelepipeds: centre + sx e0 + sy e1 + sz e2 (s = -1 or 1), half-edges e_a with h on axis a and the other
    // components in [-h/3, h/3] (diagonally dominant: positive orientation, as the rotated cubes of the tests).
    for (int c = 0; c < BOXES; ++c) {
        const int big = c % 4 == 0;
        const i64 h = big ? 1500 + (i64)(next(&s) % 1501) : 300 + (i64)(next(&s) % 701);
        const i64 cx = (i64)(next(&s) % 8001) - 4000, cy = (i64)(next(&s) % 6001) - 3000;
        const i64 cz = big ? 600 + (i64)(next(&s) % 1801) : 1200 + (i64)(next(&s) % 8001);
        i64 e[3][3];
        for (int a = 0; a < 3; ++a) {
            for (int k = 0; k < 3; ++k) e[a][k] = a == k ? h : (i64)(next(&s) % (u64)(2 * (h / 3) + 1)) - h / 3;
        }
        // Alpha 0.5 on every third box (the same at its 8 corners): gfx_ps_gbuffer exports a NaN depth there.
        const float alpha = c % 3 == 1 ? 0.5f : 1.0f;
        for (int i = 0; i < 8; ++i) {
            const i64 sx = (i & 1) ? 1 : -1, sy = (i & 2) ? 1 : -1, sz = (i & 4) ? 1 : -1;
            vertex(8 * c + i, cx + sx * e[0][0] + sy * e[1][0] + sz * e[2][0], cy + sx * e[0][1] + sy * e[1][1] + sz * e[2][1],
                   cz + sx * e[0][2] + sy * e[1][2] + sz * e[2][2], alpha, &s);
        }
    }
    // Faces (-x +x -y +y -z +z), two triangles each, counter-clockwise on the screen seen from outside.
    static const int faces[6][4] = {{0, 4, 6, 2}, {1, 3, 7, 5}, {0, 1, 5, 4}, {2, 6, 7, 3}, {0, 2, 3, 1}, {4, 5, 7, 6}};
    for (int k = 0; k < INDEX_BYTES; ++k) indices[k] = 0xEE;
    int n = 0;
    for (int c = 0; c < BOXES; ++c) {
        for (int f = 0; f < 6; ++f) {
            const int q[6] = {faces[f][0], faces[f][1], faces[f][2], faces[f][0], faces[f][2], faces[f][3]};
            for (int k = 0; k < 6; ++k, ++n) {
                const int v = 8 * c + q[k];
                indices[2 * n] = (unsigned char)v;
                indices[2 * n + 1] = (unsigned char)(v >> 8);
            }
        }
    }
    // Camera at the origin: w = z, z / w = 0 at w = 1, 1 at w = 8 (the matrix of scene3d).
    const float a = 8.0f / 7.0f, cc = -8.0f / 7.0f;
    for (int k = 0; k < 16; ++k) matrix[k] = 0.0f;
    matrix[0] = 1.2f;
    matrix[5] = 1.6f;
    matrix[10] = a;
    matrix[11] = cc;
    matrix[14] = 1.0f;
    for (int k = 0; k < 8; ++k) pvg_create(&b, kTargets[k], W, H);
    pvg_create(&b, 1, 12, N);
    pvg_create(&b, 2, 16, 1);
    pvg_create(&b, 4, W, H);
    pvg_create(&b, 5, 64, INDEX_BYTES / 256);
    pvg_create(&b, 13, 32, 32);
    pvg_transfer(&b, PVG_UPLOAD, 1, 0, 0, 12, N, vb, 48);
    pvg_transfer(&b, PVG_UPLOAD, 2, 0, 0, 16, 1, matrix, 64);
    pvg_transfer(&b, PVG_UPLOAD, 5, 0, 0, 64, INDEX_BYTES / 256, indices, 256);
    load(&b, PVG_LOAD_RDNA_VS, 0, rdna_gfx_vs_transform_flags, rdna_gfx_vs_transform, sizeof(rdna_gfx_vs_transform) / 4);
    load(&b, PVG_LOAD_RDNA_PS, 1, rdna_gfx_ps_gbuffer_flags, rdna_gfx_ps_gbuffer, sizeof(rdna_gfx_ps_gbuffer) / 4);
    load(&b, PVG_LOAD_RDNA_PS, 2, rdna_gfx_ps_mrt8_flags, rdna_gfx_ps_mrt8, sizeof(rdna_gfx_ps_mrt8) / 4);
    load(&b, PVG_LOAD_RDNA_PS, 3, rdna_gfx_ps_colour_flags, rdna_gfx_ps_colour, sizeof(rdna_gfx_ps_colour) / 4);
    report("chargement : ", pvg_submit(&b));

    const u32 depthLess = PVG_3D_DEPTH_TEST | PVG_3D_DEPTH_WRITE | PVG_3D_COMPARE(PVG_LESS);
    const u32 gbuffer3[8] = {0, 6, 7, PVG_NO_BUFFER, PVG_NO_BUFFER, PVG_NO_BUFFER, PVG_NO_BUFFER, PVG_NO_BUFFER};
    const u32 one[8] = {0, PVG_NO_BUFFER, PVG_NO_BUFFER, PVG_NO_BUFFER, PVG_NO_BUFFER, PVG_NO_BUFFER, PVG_NO_BUFFER, PVG_NO_BUFFER};
    const u32 gbuffer2[8] = {0, 6, PVG_NO_BUFFER, PVG_NO_BUFFER, PVG_NO_BUFFER, PVG_NO_BUFFER, PVG_NO_BUFFER, PVG_NO_BUFFER};
    scene(&b, "G-buffer (3 cibles et mrtz, faces arriere eliminees) : ", gbuffer3, 4, 1, depthLess | PVG_3D_CULL_BACK);
    scene(&b, "8 cibles (profondeur, faces arriere eliminees) : ", kTargets, 4, 2, depthLess | PVG_3D_CULL_BACK);
    scene(&b, "une cible sans profondeur, faces arriere eliminees : ", one, PVG_NO_BUFFER, 3, PVG_3D_CULL_BACK);
    scene(&b, "une cible sans profondeur, faces avant horaires eliminees : ", one, PVG_NO_BUFFER, 3,
          PVG_3D_CULL_FRONT | PVG_3D_FRONT_CLOCKWISE);
    scene(&b, "G-buffer sans mrt2 ni elimination : ", gbuffer2, 4, 1, depthLess);

    // Refusals.
    u32 t[8];
    for (int k = 0; k < 8; ++k) t[k] = PVG_NO_BUFFER;
    t[0] = 0;
    t[1] = 6;
    refused(&b, "cible non exportee : ", t, 3, 0);
    t[1] = PVG_NO_BUFFER;
    t[3] = 0;
    refused(&b, "meme surface pour deux cibles : ", t, 2, 0);
    t[3] = 13;
    refused(&b, "cibles de tailles differentes : ", t, 2, 0);
    refused(&b, "aucune cible : ", kNone, 2, 0);
    t[3] = PVG_NO_BUFFER;
    refused(&b, "etat inconnu : ", t, 2, 0x1000);
    ps5v_exit(0);
}
