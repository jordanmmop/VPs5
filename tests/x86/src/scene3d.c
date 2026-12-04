// Scenes 3D sur le pipeline graphique RDNA 2 (v0.13 ; decoupage de la v0.14 : rejet
// hors du volume de vue, bande de garde sans profondeur, plans de la vue avec) : un sol
// en grille qui traverse les plans proche et lointain, des triangles devant la camera, des triangles
// transparents ; dessin indexe (indices 16 bits pour les opaques, 32 bits pour les
// transparents), surface de profondeur (test et ecriture), melange avec l'alpha
// exporte (DRAW_RDNA_3D), trois positions de camera. Shaders du projet compiles par
// LLVM (tests/rdna/gfx_vs_transform.ll, gfx_ps_colour.ll), pas des shaders PS5.
// Les images et les profondeurs relues (rendu de reference) sont recalculees
// independamment en Python (scripts/x86-test-outputs.py scene3d).
#include "ps5v_gpu.h"
#include "rdna_graphics.h"

enum { W = 64, H = 48, GRID = 7, EXTRA = 16, CLEAR_TRIANGLES = 8 };
enum { N_EXTRA = 3 * EXTRA, N_GRID = GRID * GRID, N_CLEAR = 3 * CLEAR_TRIANGLES, N = N_EXTRA + N_GRID + N_CLEAR };
enum { OPAQUE = 3 * EXTRA + 6 * (GRID - 1) * (GRID - 1), OFFSET16 = 6, OFFSET32 = 552, INDEX_BYTES = 768 };
static u32 words[16384];
static float vb[N * 12];
static u32 pixels[W * H];
static u32 depth[W * H];
static float matrix[16];
static unsigned char indices[INDEX_BYTES];
static u64 hashes[6];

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

// Coordinates in thousandths: one float division, the same in the program and in Python.
static float milli(i64 v) { return (float)v / 1000.0f; }

static void vertex(int k, i64 x, i64 y, i64 z, u32 alpha255, u64* s) {
    volatile float* p = vb + 12 * k;  // separate stores (the interpreter has no vmovlps)
    p[0] = milli(x);
    p[1] = milli(y);
    p[2] = milli(z);
    p[3] = 1.0f;
    for (int c = 0; c < 3; ++c) p[4 + c] = (float)(int)(next(s) % 256) / 255.0f;
    p[7] = (float)alpha255 / 255.0f;
    p[8] = (float)(int)(next(s) % 1024) / 1024.0f;
    p[9] = (float)(int)(next(s) % 1024) / 1024.0f;
    p[10] = 0.0f;
    p[11] = 0.0f;
}

// A triangle around a centre (thousandths), its depths 0.2 at least.
static void triangle(int first, i64 zMin, i64 zRange, u32 alpha255, u64* s) {
    const i64 cx = (i64)(next(s) % 4001) - 2000, cy = (i64)(next(s) % 2401) - 1200, cz = zMin + (i64)(next(s) % (u64)(zRange + 1));
    for (int k = 0; k < 3; ++k) {
        const i64 x = cx + (i64)(next(s) % 1601) - 800, y = cy + (i64)(next(s) % 1201) - 600;
        i64 z = cz + (i64)(next(s) % 2001) - 1000;
        if (z < 200) z = 200;
        vertex(first + k, x, y, z, alpha255, s);
    }
}

// DRAW_RDNA_3D on surface 0: vertex shader 0, pixel shader 1, vertex pool = surface 1, matrix = surface 2,
// indices = surface 5.
static void draw3d(pvg_buffer* b, u32 depthSurface, u32 count, u32 indexSurface, u32 offset, u32 state) {
    pvg_header(b, PVG_DRAW_RDNA_3D, 24);
    pvg_word(b, 0);
    pvg_word(b, depthSurface);
    pvg_word(b, 0);
    pvg_word(b, 1);
    pvg_word(b, count);
    pvg_word(b, indexSurface);
    pvg_word(b, offset);
    pvg_word(b, state);
    pvg_word(b, 1);
    pvg_word(b, 2);
    for (int k = 0; k < 6; ++k) pvg_word(b, PVG_NO_BUFFER);
    for (int k = 0; k < 8; ++k) pvg_word(b, 0);
}

// Camera at z = cam (thousandths): w = z - cam, z / w = 0 at w = 1, 1 at w = 8.
static void camera(pvg_buffer* b, i64 cam) {
    const float a = 8.0f / 7.0f, c = -8.0f / 7.0f, z = milli(cam);
    volatile float t = a * z;  // no fused multiply-add: the same rounding as the Python model
    for (int k = 0; k < 16; ++k) matrix[k] = 0.0f;
    matrix[0] = 1.2f;
    matrix[5] = 1.6f;
    matrix[10] = a;
    matrix[11] = c - t;
    matrix[14] = 1.0f;
    matrix[15] = -z;
    pvg_transfer(b, PVG_UPLOAD, 2, 0, 0, 16, 1, matrix, 64);
}

static void render(pvg_buffer* b, int frame, i64 cam) {
    camera(b, cam);
    pvg_clear(b, 0, 0, 0, W, H, 0xFF302010u);
    pvg_clear(b, 4, 0, 0, W, H, 0x3F800000u);  // depth 1.0
    draw3d(b, 4, OPAQUE, 5, OFFSET16, PVG_3D_DEPTH_TEST | PVG_3D_DEPTH_WRITE | PVG_3D_COMPARE(PVG_LESS));
    draw3d(b, 4, N_CLEAR, 5, OFFSET32, PVG_3D_INDEX32 | PVG_3D_DEPTH_TEST | PVG_3D_COMPARE(PVG_LESS_OR_EQUAL) | PVG_3D_BLEND);
    pvg_present(b, 0);
    pvg_transfer(b, PVG_DOWNLOAD, 0, 0, 0, W, H, pixels, W * 4);
    pvg_transfer(b, PVG_DOWNLOAD, 4, 0, 0, W, H, depth, W * 4);
    const i64 r = pvg_submit(b);
    if (r != 0) {
        report("image : ", r);
        return;
    }
    hashes[2 * frame] = fnv_step(FNV_START, pixels, sizeof(pixels));
    hashes[2 * frame + 1] = fnv_step(FNV_START, depth, sizeof(depth));
}

void _start(void) {
    pvg_buffer b = {words, 0, 16384};
    u64 s = 0x3D5CE7E0B1A5ULL;
    // Pool: the free opaque triangles (first: DRAW_RDNA draws vertices 0..n-1), the ground grid, the
    // transparent triangles.
    for (int t = 0; t < EXTRA; ++t) triangle(3 * t, 300, 9200, 255, &s);
    for (int j = 0; j < GRID; ++j) {
        for (int i = 0; i < GRID; ++i) vertex(N_EXTRA + j * GRID + i, 1000 * i - 3000, 700 + (i64)(next(&s) % 500), 400 + 1600 * j, 255, &s);
    }
    for (int t = 0; t < CLEAR_TRIANGLES; ++t) triangle(N_EXTRA + N_GRID + 3 * t, 1500, 5500, 51 + (u32)(next(&s) % 154), &s);
    // Indices: 16-bit opaque list from byte 6 (free triangles, then two per grid cell), 32-bit transparent
    // list from byte 552.
    for (int k = 0; k < INDEX_BYTES; ++k) indices[k] = 0xEE;
    int n = 0;
    for (int v = 0; v < N_EXTRA; ++v, ++n) {
        indices[OFFSET16 + 2 * n] = (unsigned char)v;
        indices[OFFSET16 + 2 * n + 1] = (unsigned char)(v >> 8);
    }
    for (int j = 0; j + 1 < GRID; ++j) {
        for (int i = 0; i + 1 < GRID; ++i) {
            const int v00 = N_EXTRA + j * GRID + i, v10 = v00 + 1, v01 = v00 + GRID, v11 = v01 + 1;
            const int cell[6] = {v00, v10, v11, v00, v11, v01};
            for (int k = 0; k < 6; ++k, ++n) {
                indices[OFFSET16 + 2 * n] = (unsigned char)cell[k];
                indices[OFFSET16 + 2 * n + 1] = (unsigned char)(cell[k] >> 8);
            }
        }
    }
    for (int k = 0; k < N_CLEAR; ++k) {
        const u32 v = (u32)(N_EXTRA + N_GRID + k);
        for (int c = 0; c < 4; ++c) indices[OFFSET32 + 4 * k + c] = (unsigned char)(v >> (8 * c));
    }
    pvg_create(&b, 0, W, H);
    pvg_create(&b, 1, 12, N);
    pvg_create(&b, 2, 16, 1);
    pvg_create(&b, 4, W, H);
    pvg_create(&b, 5, 64, INDEX_BYTES / 256);
    pvg_transfer(&b, PVG_UPLOAD, 1, 0, 0, 12, N, vb, 48);
    pvg_transfer(&b, PVG_UPLOAD, 5, 0, 0, 64, INDEX_BYTES / 256, indices, 256);
    load(&b, PVG_LOAD_RDNA_VS, 0, rdna_gfx_vs_transform_flags, rdna_gfx_vs_transform, sizeof(rdna_gfx_vs_transform) / 4);
    load(&b, PVG_LOAD_RDNA_PS, 1, rdna_gfx_ps_colour_flags, rdna_gfx_ps_colour, sizeof(rdna_gfx_ps_colour) / 4);
    report("chargement : ", pvg_submit(&b));

    render(&b, 0, 0);
    render(&b, 1, 1500);   // camera forward: more of the scene behind the near plane
    render(&b, 2, -1000);  // camera back: more of it beyond the far plane
    report_hash("images (couleur, profondeur ; 3 cameras) : ", fnv_step(FNV_START, hashes, sizeof(hashes)));

    // DRAW_RDNA (0x0F), no index nor depth: the free triangles, clipped as well since v0.13.
    camera(&b, 0);
    pvg_clear(&b, 0, 0, 0, W, H, 0xFF000000u);
    pvg_header(&b, PVG_DRAW_RDNA, 20);
    pvg_word(&b, 0);
    pvg_word(&b, 0);
    pvg_word(&b, 1);
    pvg_word(&b, N_EXTRA);
    pvg_word(&b, 1);
    pvg_word(&b, 2);
    for (int k = 0; k < 6; ++k) pvg_word(&b, PVG_NO_BUFFER);
    for (int k = 0; k < 8; ++k) pvg_word(&b, 0);
    pvg_transfer(&b, PVG_DOWNLOAD, 0, 0, 0, W, H, pixels, W * 4);
    const i64 r = pvg_submit(&b);
    if (r != 0) {
        report("DRAW_RDNA : ", r);
    } else {
        report_hash("DRAW_RDNA sans profondeur (decoupe) : ", fnv_step(FNV_START, pixels, sizeof(pixels)));
    }

    // Refusals.
    draw3d(&b, 2, OPAQUE, 5, OFFSET16, PVG_3D_DEPTH_TEST | PVG_3D_COMPARE(PVG_LESS));
    report("profondeur d'une autre taille : ", pvg_submit(&b));
    draw3d(&b, 4, OPAQUE, 5, OFFSET16, PVG_3D_DEPTH_WRITE);
    report("surface de profondeur sans test : ", pvg_submit(&b));
    draw3d(&b, PVG_NO_BUFFER, OPAQUE, 5, OFFSET16, PVG_3D_DEPTH_TEST);
    report("test sans surface de profondeur : ", pvg_submit(&b));
    draw3d(&b, PVG_NO_BUFFER, N_CLEAR, 5, OFFSET32 + 2, PVG_3D_INDEX32);
    report("indices 32 bits non alignes : ", pvg_submit(&b));
    draw3d(&b, PVG_NO_BUFFER, N_CLEAR, 5, INDEX_BYTES - 8, PVG_3D_INDEX32);
    report("indices au-dela de la surface : ", pvg_submit(&b));
    draw3d(&b, PVG_NO_BUFFER, 3, 5, 0, 0x1000);
    report("etat inconnu : ", pvg_submit(&b));
    ps5v_exit(0);
}
