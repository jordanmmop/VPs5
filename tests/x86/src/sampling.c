// Echantillonnage des textures (v0.15) : image_sample (LOD implicite, precede de
// s_wqm_b32), image_sample_l et image_sample_lz (adresses NSA) avec l'echantillonneur
// du projet : filtre au plus proche ou bilineaire, repetition, bord ou miroir en u
// et en v (bits 12..8 du mot de texture de DRAW_RDNA). Un carre couvrant la cible,
// les 18 etats sur 5 jeux de coordonnees (agrandie, reduite, bords exacts des
// texels, non finies, NaN) ; des triangles en perspective echantillonnant deux
// textures avec deux echantillonneurs ; puis 4 refus. Shaders du projet compiles
// par LLVM (tests/rdna/gfx_vs_basic.ll, gfx_ps_sample.ll, gfx_ps_sample_uv.ll), pas
// des shaders PS5. Les images sont recalculees independamment en Python
// (scripts/x86-test-outputs.py sampling).
#include "ps5v_gpu.h"
#include "rdna_graphics.h"

enum { W = 64, H = 48, TRIANGLES = 20, N = 3 * TRIANGLES, SETS = 5 };
static u32 words[16384];
static float vb[N * 12];
static u32 pixels[W * H];
static u32 tex0[13 * 10];
static u32 tex1[16 * 8];
static u32 patched[sizeof(rdna_gfx_ps_sample) / 4];
static u64 hashes[9 * SETS];  // image hashes, hashed together (fnv_step not inlined: Clang would extract the bytes
                              // of a register with bextr, which the interpreter does not have)

__attribute__((noinline)) static u64 fnv_step(u64 h, const void* p0, u64 n) {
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

// Texture word (v0.15): surface, bit 8 bilinear, bits 10..9 addressing of u, bits 12..11 of v
// (0 repeat, 1 clamp to edge, 2 mirrored repeat).
static u32 texture_word(u32 surface, u32 state) { return surface | state << 8; }

// DRAW_RDNA on surface 0: vertex shader 0, vertex buffer = surface 1, matrix = surface 2.
static void draw(pvg_buffer* b, u32 ps, u32 count, const u32 textures[4], const u32 constants[8]) {
    pvg_header(b, PVG_DRAW_RDNA, 20);
    pvg_word(b, 0);
    pvg_word(b, 0);
    pvg_word(b, ps);
    pvg_word(b, count);
    pvg_word(b, 1);
    pvg_word(b, 2);
    pvg_word(b, PVG_NO_BUFFER);
    pvg_word(b, PVG_NO_BUFFER);
    for (int k = 0; k < 4; ++k) pvg_word(b, textures[k]);
    for (int k = 0; k < 8; ++k) pvg_word(b, constants[k]);
}

// Clears, draws, reads surface 0 back; returns the hash of its pixels (0 and the error printed if refused).
static u64 render(pvg_buffer* b, const char* label, u32 ps, u32 count, const u32 textures[4], const u32 constants[8]) {
    pvg_clear(b, 0, 0, 0, W, H, 0xFF302010u);
    draw(b, ps, count, textures, constants);
    pvg_transfer(b, PVG_DOWNLOAD, 0, 0, 0, W, H, pixels, W * 4);
    const i64 r = pvg_submit(b);
    if (r != 0) {
        report(label, r);
        return 0;
    }
    return fnv_step(FNV_START, pixels, sizeof(pixels));
}

static void vertex(int k, float x, float y, float w, u64* s) {
    volatile float* p = vb + 12 * k;  // separate stores (the interpreter has no vmovlps)
    p[0] = x * w;
    p[1] = y * w;
    p[2] = 0.5f * w;
    p[3] = w;
    for (int c = 0; c < 4; ++c) p[4 + c] = (float)(int)(next(s) % 256) / 255.0f;
    p[8] = (float)(int)(next(s) % 1024) / 1024.0f;
    p[9] = (float)(int)(next(s) % 1024) / 1024.0f;
    p[10] = 0.0f;
    p[11] = 0.0f;
}

// gfx_ps_sample: s = (x + 0.5) c0 + c1, t = (y + 0.5) c2 + c3 (float bits); the texture of each set.
static const u32 kSets[SETS][5] = {
    {3, 0x3D200000u, 0xBF400000u, 0x3D600000u, 0xBF400000u},  // 13 x 10, magnified: 0.0390625, -0.75, 0.0546875, -0.75
    {3, 0x3DE00000u, 0xC0400000u, 0x3E100000u, 0xC0400000u},  // 13 x 10, minified: 0.109375, -3, 0.140625, -3
    {4, 0x3D800000u, 0xBF080000u, 0x3E000000u, 0xBF100000u},  // 16 x 8, texel edges: 0.0625, -0.53125, 0.125, -0.5625
    {3, 0x7E800000u, 0x00000000u, 0xFE800000u, 0x00000000u},  // 13 x 10, 2^126 and -2^126: beyond 2^30 texels, infinite
    {3, 0x3D200000u, 0xBF400000u, 0x00000000u, 0x7FC00000u},  // 13 x 10, t = NaN
};

void _start(void) {
    pvg_buffer b = {words, 0, 16384};
    u64 s = 0x5A3B1E5EED15ULL;
    for (int i = 0; i < 13 * 10; ++i) tex0[i] = (u32)next(&s);
    for (int i = 0; i < 16 * 8; ++i) tex1[i] = (u32)next(&s);
    pvg_create(&b, 0, W, H);
    pvg_create(&b, 1, 12, N);
    pvg_create(&b, 2, 16, 1);
    pvg_create(&b, 3, 13, 10);
    pvg_create(&b, 4, 16, 8);
    pvg_transfer(&b, PVG_UPLOAD, 3, 0, 0, 13, 10, tex0, 13 * 4);
    pvg_transfer(&b, PVG_UPLOAD, 4, 0, 0, 16, 8, tex1, 16 * 4);
    load(&b, PVG_LOAD_RDNA_VS, 0, rdna_gfx_vs_basic_flags, rdna_gfx_vs_basic, sizeof(rdna_gfx_vs_basic) / 4);
    load(&b, PVG_LOAD_RDNA_PS, 1, rdna_gfx_ps_sample_flags, rdna_gfx_ps_sample, sizeof(rdna_gfx_ps_sample) / 4);
    load(&b, PVG_LOAD_RDNA_PS, 2, rdna_gfx_ps_sample_uv_flags, rdna_gfx_ps_sample_uv, sizeof(rdna_gfx_ps_sample_uv) / 4);
    report("chargement : ", pvg_submit(&b));

    // A square covering the target (two triangles), the 18 states on each set of coordinates: one hash per filter.
    static const float corners[6][2] = {{-1, -1}, {1, -1}, {-1, 1}, {1, -1}, {1, 1}, {-1, 1}};
    for (int k = 0; k < 6; ++k) vertex(k, corners[k][0], corners[k][1], 1.0f, &s);
    pvg_transfer(&b, PVG_UPLOAD, 1, 0, 0, 12, 6, vb, 48);
    for (u32 filter = 0; filter < 2; ++filter) {
        int n = 0;
        for (int set = 0; set < SETS; ++set) {
            const u32 c[8] = {kSets[set][1], kSets[set][2], kSets[set][3], kSets[set][4], 0, 0, 0, 0};
            for (u32 au = 0; au < 3; ++au) {
                for (u32 av = 0; av < 3; ++av) {
                    const u32 t[4] = {texture_word(kSets[set][0], filter | au << 1 | av << 3), PVG_NO_TEXTURE, PVG_NO_TEXTURE,
                                      PVG_NO_TEXTURE};
                    hashes[n++] = render(&b, "image_sample : ", 1, 6, t, c);
                }
            }
        }
        report_hash(filter ? "bilineaire (9 adressages x 5 jeux de coordonnees) : " : "plus proche (9 adressages x 5 jeux de coordonnees) : ",
                    fnv_step(FNV_START, hashes, sizeof(u64) * 9 * SETS));
    }

    // Triangles on the 1/16-pixel grid in perspective (w = 0.5 to 4): image_sample_l of texture 1 (surface 3) and
    // image_sample_lz of texture 2 (surface 4), s = 3 u - 1, t = 2.5 v - 0.75, LOD 1 (ignored); three pairs of states.
    for (int v = 0; v < N; ++v) {
        const float xs = (float)((int)(next(&s) % (96 * 16)) - 16 * 16) / 16.0f;
        const float ys = (float)((int)(next(&s) % (72 * 16)) - 12 * 16) / 16.0f;
        float w = 0.5f;
        for (u64 k = next(&s) % 4; k > 0; --k) w *= 2.0f;
        vertex(v, xs / 32.0f - 1.0f, ys / 24.0f - 1.0f, w, &s);
    }
    pvg_transfer(&b, PVG_UPLOAD, 1, 0, 0, 12, N, vb, 48);
    static const u32 kPairs[3][2] = {{1 | 2 << 1 | 0 << 3, 0 | 1 << 1 | 2 << 3}, {0, 1 | 1 << 1 | 1 << 3}, {1 | 0 << 1 | 2 << 3, 2 << 1 | 0 << 3}};
    const u32 uvc[8] = {0x40400000u, 0xBF800000u, 0x40200000u, 0xBF400000u, 0x3F800000u, 0, 0, 0};  // 3, -1, 2.5, -0.75, 1
    for (int k = 0; k < 3; ++k) {
        const u32 t[4] = {PVG_NO_TEXTURE, texture_word(3, kPairs[k][0]), texture_word(4, kPairs[k][1]), PVG_NO_TEXTURE};
        hashes[k] = render(&b, "image_sample_l / _lz : ", 2, N, t, uvc);
    }
    report_hash("image_sample_l et image_sample_lz (perspective, 3 paires d'etats) : ", fnv_step(FNV_START, hashes, sizeof(u64) * 3));

    // Refusals.
    const u32 c0[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    const u32 bad[3] = {texture_word(3, 3u << 1), texture_word(3, 1u << 10), PVG_NO_TEXTURE};  // v0.16: bit 18 (bits 17..13: levels)
    const char* const labels[2] = {"adressage 3 : ", "bits 31 a 18 : "};
    for (int k = 0; k < 2; ++k) {
        const u32 t[4] = {bad[k], PVG_NO_TEXTURE, PVG_NO_TEXTURE, PVG_NO_TEXTURE};
        draw(&b, 1, 6, t, c0);
        report(labels[k], pvg_submit(&b));
    }
    load(&b, PVG_LOAD_RDNA_VS, 3, 0, rdna_gfx_ps_sample, sizeof(rdna_gfx_ps_sample) / 4);
    report("echantillonnage dans un shader de sommets : ", pvg_submit(&b));
    for (u32 k = 0; k < sizeof(patched) / 4; ++k) patched[k] = rdna_gfx_ps_sample[k];
    patched[0] = 0xBE85037Eu;  // s_mov_b32 s5, exec_lo: word 5 of the descriptor (the sampler's addressing of u)
    load(&b, PVG_LOAD_RDNA_PS, 3, rdna_gfx_ps_sample_flags, patched, sizeof(patched) / 4);
    report("echantillonneur ecrit par le programme : ", pvg_submit(&b));
    ps5v_exit(0);
}
