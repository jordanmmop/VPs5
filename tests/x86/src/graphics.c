// Pipeline graphique RDNA 2 (v0.12) : shaders de sommets qui lisent leurs sommets
// dans un tampon et exportent position et parametres, shaders de pixels qui les
// interpolent (v_interp_*) et exportent leur couleur. Code machine gfx1030 de
// shaders ecrits pour le projet en LLVM IR (tests/rdna/gfx_*.ll) et compiles par
// le backend AMDGPU libre de LLVM : LOAD_RDNA_VS, LOAD_RDNA_PS, DRAW_RDNA. Ce ne
// sont pas des shaders PS5. Les images relues (rendu de reference) sont recalculees
// independamment en Python a partir des sources (scripts/x86-test-outputs.py graphics).
#include "ps5v_gpu.h"
#include "rdna_graphics.h"

enum { W = 64, H = 48, TRIANGLES = 20 };
static u32 words[16384];
static float vb[3 * TRIANGLES * 12];
static u32 pixels[W * H];
static u32 texture[16 * 16];
static float matrix[16];
static u64 frame_hashes[5];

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

// DRAW_RDNA on surface 0: vertex buffer = surface 1, matrix = surface 2, texture = surface 3.
static void draw(pvg_buffer* b, u32 vs, u32 ps, u32 count) {
    pvg_header(b, PVG_DRAW_RDNA, 20);
    pvg_word(b, 0);
    pvg_word(b, vs);
    pvg_word(b, ps);
    pvg_word(b, count);
    pvg_word(b, 1);
    pvg_word(b, 2);
    pvg_word(b, PVG_NO_BUFFER);
    pvg_word(b, PVG_NO_BUFFER);
    pvg_word(b, 3);
    for (int k = 0; k < 3; ++k) pvg_word(b, PVG_NO_TEXTURE);
    for (int k = 0; k < 8; ++k) pvg_word(b, 0);
}

static void upload_vertices(pvg_buffer* b) { pvg_transfer(b, PVG_UPLOAD, 1, 0, 0, 12, 3 * TRIANGLES, vb, 48); }

// Clears, draws, presents and reads surface 0 back; returns the hash of its pixels (or prints the error).
static u64 render(pvg_buffer* b, const char* label, u32 vs, u32 ps) {
    pvg_clear(b, 0, 0, 0, W, H, 0xFF000000u);
    draw(b, vs, ps, 3 * TRIANGLES);
    pvg_present(b, 0);
    pvg_transfer(b, PVG_DOWNLOAD, 0, 0, 0, W, H, pixels, W * 4);
    const i64 r = pvg_submit(b);
    if (r != 0) {
        report(label, r);
        return 0;
    }
    const u64 h = fnv_step(FNV_START, pixels, sizeof(pixels));
    if (label) report_hash(label, h);
    return h;
}

void _start(void) {
    pvg_buffer b = {words, 0, 16384};
    u64 s = 0x6A11E2C0FFEEULL;
    for (int i = 0; i < 256; ++i) texture[i] = (u32)next(&s);
    // Triangles on the 1/16-pixel grid (clip coordinates, w = 1), colours, texture coordinates.
    for (int v = 0; v < 3 * TRIANGLES; ++v) {
        float* p = vb + 12 * v;
        const float xs = (float)((int)(next(&s) % (96 * 16)) - 16 * 16) / 16.0f;
        const float ys = (float)((int)(next(&s) % (72 * 16)) - 12 * 16) / 16.0f;
        p[0] = xs / 32.0f - 1.0f;
        p[1] = ys / 24.0f - 1.0f;
        p[2] = 0.5f;
        p[3] = 1.0f;
        for (int c = 0; c < 4; ++c) p[4 + c] = (float)(int)(next(&s) % 256) / 255.0f;
        volatile float* q = p;  // separate stores (the interpreter has no vmovlps)
        q[8] = (float)(int)(next(&s) % 1024) / 1024.0f;
        q[9] = (float)(int)(next(&s) % 1024) / 1024.0f;
        q[10] = 0.0f;
        q[11] = 0.0f;
    }
    pvg_create(&b, 0, W, H);
    pvg_create(&b, 1, 12, 3 * TRIANGLES);
    pvg_create(&b, 2, 16, 1);
    pvg_create(&b, 3, 16, 16);
    pvg_transfer(&b, PVG_UPLOAD, 3, 0, 0, 16, 16, texture, 64);
    upload_vertices(&b);
    load(&b, PVG_LOAD_RDNA_VS, 0, rdna_gfx_vs_basic_flags, rdna_gfx_vs_basic, sizeof(rdna_gfx_vs_basic) / 4);
    load(&b, PVG_LOAD_RDNA_VS, 1, rdna_gfx_vs_transform_flags, rdna_gfx_vs_transform, sizeof(rdna_gfx_vs_transform) / 4);
    load(&b, PVG_LOAD_RDNA_PS, 2, rdna_gfx_ps_colour_flags, rdna_gfx_ps_colour, sizeof(rdna_gfx_ps_colour) / 4);
    load(&b, PVG_LOAD_RDNA_PS, 3, rdna_gfx_ps_texture_flags, rdna_gfx_ps_texture, sizeof(rdna_gfx_ps_texture) / 4);
    load(&b, PVG_LOAD_RDNA_PS, 4, rdna_gfx_ps_checker_flags, rdna_gfx_ps_checker, sizeof(rdna_gfx_ps_checker) / 4);
    load(&b, PVG_LOAD_RDNA_PS, 5, rdna_gfx_ps_bits_flags, rdna_gfx_ps_bits, sizeof(rdna_gfx_ps_bits) / 4);
    report("chargement : ", pvg_submit(&b));

    render(&b, "couleur interpolee : ", 0, 2);
    render(&b, "texture x couleur : ", 0, 3);
    render(&b, "damier (interpolation lineaire, position) : ", 0, 4);
    // Perspective on the grid: each vertex multiplied by a power of two (w = 0.5 to 4).
    for (int v = 0; v < 3 * TRIANGLES; ++v) {
        float w = 0.5f;
        for (u64 k = next(&s) % 4; k > 0; --k) w *= 2.0f;
        for (int c = 0; c < 4; ++c) vb[12 * v + c] *= w;
    }
    upload_vertices(&b);
    render(&b, "bits de l'interpolation (perspective) : ", 0, 5);
    // Free perspective: a tilted plane, w = 1 + a y, five images.
    for (int v = 0; v < 3 * TRIANGLES; ++v) {
        vb[12 * v] = (float)((int)(next(&s) % 2001) - 1000) / 1000.0f;
        vb[12 * v + 1] = (float)((int)(next(&s) % 1201) - 600) / 1000.0f;
        vb[12 * v + 2] = 0.0f;
        vb[12 * v + 3] = 1.0f;
    }
    upload_vertices(&b);
    for (int frame = 0; frame < 5; ++frame) {
        const float a = 0.25f * (float)(frame + 1);
        const float m[16] = {0.9f, 0.0f, 0.0f, 0.05f, 0.0f, 0.9f, 0.0f, 0.1f, 0.0f, 0.5f * a, 0.0f, 0.5f, 0.0f, a, 0.0f, 1.0f};
        for (int k = 0; k < 16; ++k) matrix[k] = m[k];
        pvg_transfer(&b, PVG_UPLOAD, 2, 0, 0, 16, 1, matrix, 64);
        frame_hashes[frame] = render(&b, 0, 1, frame % 2 ? 3 : 2);
    }
    report_hash("perspective libre (5 images) : ", fnv_step(FNV_START, frame_hashes, sizeof(frame_hashes)));

    // Refusals.
    pvg_header(&b, PVG_DRAW_RDNA, 20);
    pvg_word(&b, 0);
    pvg_word(&b, 0);
    pvg_word(&b, 2);
    pvg_word(&b, 4);
    for (int k = 0; k < 16; ++k) pvg_word(&b, k < 4 ? (k == 0 ? 1 : PVG_NO_BUFFER) : (k < 8 ? PVG_NO_TEXTURE : 0));
    report("4 sommets (pas un multiple de 3) : ", pvg_submit(&b));
    draw(&b, 2, 2, 3);
    report("shader de pixels comme shader de sommets : ", pvg_submit(&b));
    load(&b, PVG_LOAD_RDNA_PS, 6, 1u << 16, rdna_gfx_ps_colour, sizeof(rdna_gfx_ps_colour) / 4);
    report("entree PERSP_SAMPLE : ", pvg_submit(&b));
    load(&b, PVG_LOAD_RDNA_VS, 6, 0, rdna_gfx_ps_colour, sizeof(rdna_gfx_ps_colour) / 4);
    report("interpolation dans un shader de sommets : ", pvg_submit(&b));
    ps5v_exit(0);
}
