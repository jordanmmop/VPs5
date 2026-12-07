// Mipmaps (v0.16) : textures a plusieurs niveaux empiles dans une surface (le niveau l,
// max(1, w >> l) x max(1, h >> l), a y = somme des hauteurs des niveaux precedents),
// niveau de detail implicite d'image_sample calcule sur les quads 2 x 2 (voies
// auxiliaires comprises), filtrage au niveau le plus proche ou lineaire entre niveaux,
// image_sample_b (biais) et image_sample_l (LOD donne). Le mot de texture de DRAW_RDNA
// porte les niveaux (bits 17..14 : niveaux - 1) et le filtrage entre niveaux (bit 13).
// Un carre couvrant la cible a 4 niveaux de detail constants x 8 etats ; des triangles
// en perspective (LOD implicite, 2 echelles x 4 etats ; biais -1.5, 0.75, 2.25 x 2 etats ;
// LOD 0.6 et 2.4) ; le carre aux seuils exacts du niveau le plus proche (biais 0.5 a 3.5) ;
// puis 3 refus. Shaders du projet compiles par LLVM
// (tests/rdna/gfx_vs_basic.ll, gfx_ps_sample.ll, gfx_ps_mip.ll, gfx_ps_mip_bias.ll,
// gfx_ps_sample_uv.ll), pas des shaders PS5. Les images sont recalculees
// independamment en Python (scripts/x86-test-outputs.py mipmaps).
#include "ps5v_gpu.h"
#include "rdna_graphics.h"

enum { W = 64, H = 48, TRIANGLES = 20, N = 3 * TRIANGLES, LAMBDAS = 4 };
enum { AW = 32, AH = 24, ALEVELS = 6, ACHAIN = 47 };  // texture A: 24 + 12 + 6 + 3 + 1 + 1 rows
enum { BW = 16, BH = 8, BLEVELS = 5, BCHAIN = 16 };   // texture B: 8 + 4 + 2 + 1 + 1 rows
static u32 words[16384];
static float vb[N * 12];
static u32 pixels[W * H];
static u32 texA[AW * ACHAIN];
static u32 texB[BW * BCHAIN];
static u64 hashes[LAMBDAS * 4];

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

// Sampler state (v0.16): bit 0 bilinear, bits 2..1 addressing of u, bits 4..3 of v (0 repeat, 1 clamp to edge,
// 2 mirrored repeat), bit 5 linear between levels, bits 9..6 levels - 1. Texture word: surface | state << 8.
static u32 state(u32 bilinear, u32 au, u32 av, u32 mip_linear, u32 levels) {
    return bilinear | au << 1 | av << 3 | mip_linear << 5 | (levels - 1) << 6;
}
static u32 texture_word(u32 surface, u32 st) { return surface | st << 8; }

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

// Levels of a w x h texture stacked in a surface of width w: random texels, the rest of each row 0.
static void chain(u32* tex, u32 w, u32 h, u32 levels, u64* s) {
    u32 y0 = 0;
    for (u32 l = 0; l < levels; ++l) {
        const u32 lw = (w >> l) ? (w >> l) : 1, lh = (h >> l) ? (h >> l) : 1;
        for (u32 y = 0; y < lh; ++y) {
            for (u32 x = 0; x < lw; ++x) tex[(y0 + y) * w + x] = (u32)next(s);
        }
        y0 += lh;
    }
}

// gfx_ps_sample on texture A: s = (x + 0.5) c0 + c1, t = (y + 0.5) c2 + c3 (float bits); level of detail
// 0.5 log2 max((32 c0)^2, (24 c2)^2) over the whole target.
static const u32 kLambdas[LAMBDAS][4] = {
    {0x3C800000u, 0xBE800000u, 0x3D000000u, 0x3DCCCCCDu},  // 1/64, -0.25, 1/32, 0.1: lambda log2 0.75 (magnified)
    {0x3DC00000u, 0x00000000u, 0x3D800000u, 0xBE99999Au},  // 3/32, 0, 1/16, -0.3: lambda log2 3 (1.58)
    {0x3E800000u, 0x3E000000u, 0x3F000000u, 0x00000000u},  // 1/4, 1/8, 1/2, 0: lambda log2 12 (3.58)
    {0x40000000u, 0x00000000u, 0x3D000000u, 0x3F333333u},  // 2, 0, 1/32, 0.7: lambda 6, beyond the last level (5)
};

void _start(void) {
    pvg_buffer b = {words, 0, 16384};
    u64 s = 0x3A7B0016F00DULL;
    chain(texA, AW, AH, ALEVELS, &s);
    chain(texB, BW, BH, BLEVELS, &s);
    pvg_create(&b, 0, W, H);
    pvg_create(&b, 1, 12, N);
    pvg_create(&b, 2, 16, 1);
    pvg_create(&b, 3, AW, ACHAIN);
    pvg_create(&b, 4, BW, BCHAIN);
    pvg_create(&b, 5, 4, 9);  // 4 x 4 + 2 x 2 + 1 x 1 + 1 x 1 + 1 x 1: at most 3 levels for a 4 x 4 level 0
    pvg_transfer(&b, PVG_UPLOAD, 3, 0, 0, AW, ACHAIN, texA, AW * 4);
    pvg_transfer(&b, PVG_UPLOAD, 4, 0, 0, BW, BCHAIN, texB, BW * 4);
    load(&b, PVG_LOAD_RDNA_VS, 0, rdna_gfx_vs_basic_flags, rdna_gfx_vs_basic, sizeof(rdna_gfx_vs_basic) / 4);
    load(&b, PVG_LOAD_RDNA_PS, 1, rdna_gfx_ps_sample_flags, rdna_gfx_ps_sample, sizeof(rdna_gfx_ps_sample) / 4);
    load(&b, PVG_LOAD_RDNA_PS, 2, rdna_gfx_ps_mip_flags, rdna_gfx_ps_mip, sizeof(rdna_gfx_ps_mip) / 4);
    load(&b, PVG_LOAD_RDNA_PS, 3, rdna_gfx_ps_mip_bias_flags, rdna_gfx_ps_mip_bias, sizeof(rdna_gfx_ps_mip_bias) / 4);
    load(&b, PVG_LOAD_RDNA_PS, 4, rdna_gfx_ps_sample_uv_flags, rdna_gfx_ps_sample_uv, sizeof(rdna_gfx_ps_sample_uv) / 4);
    report("chargement : ", pvg_submit(&b));

    // A square covering the target (two triangles), 4 levels of detail x 8 states: one hash per filtering between
    // levels (nearest or bilinear, repeat or mirrored repeat).
    static const float corners[6][2] = {{-1, -1}, {1, -1}, {-1, 1}, {1, -1}, {1, 1}, {-1, 1}};
    for (int k = 0; k < 6; ++k) vertex(k, corners[k][0], corners[k][1], 1.0f, &s);
    pvg_transfer(&b, PVG_UPLOAD, 1, 0, 0, 12, 6, vb, 48);
    for (u32 mip = 0; mip < 2; ++mip) {
        int n = 0;
        for (int set = 0; set < LAMBDAS; ++set) {
            const u32 c[8] = {kLambdas[set][0], kLambdas[set][1], kLambdas[set][2], kLambdas[set][3], 0, 0, 0, 0};
            for (u32 filter = 0; filter < 2; ++filter) {
                for (u32 mode = 0; mode <= 2; mode += 2) {
                    const u32 t[4] = {texture_word(3, state(filter, mode, mode, mip, ALEVELS)), PVG_NO_TEXTURE, PVG_NO_TEXTURE,
                                      PVG_NO_TEXTURE};
                    hashes[n++] = render(&b, "image_sample : ", 1, 6, t, c);
                }
            }
        }
        report_hash(mip ? "lineaire entre niveaux (4 niveaux de detail x 4 etats) : " : "niveau le plus proche (4 niveaux de detail x 4 etats) : ",
                    fnv_step(FNV_START, hashes, sizeof(u64) * LAMBDAS * 4));
    }

    // Triangles on the 1/16-pixel grid in perspective (w = 0.5 to 4).
    for (int v = 0; v < N; ++v) {
        const float xs = (float)((int)(next(&s) % (96 * 16)) - 16 * 16) / 16.0f;
        const float ys = (float)((int)(next(&s) % (72 * 16)) - 12 * 16) / 16.0f;
        float w = 0.5f;
        for (u64 k = next(&s) % 4; k > 0; --k) w *= 2.0f;
        vertex(v, xs / 32.0f - 1.0f, ys / 24.0f - 1.0f, w, &s);
    }
    pvg_transfer(&b, PVG_UPLOAD, 1, 0, 0, 12, N, vb, 48);

    // gfx_ps_mip: image_sample of texture A at s = c0 u + c1, t = c2 v + c3 (interpolated u, v), the level of detail of
    // each quad from its lanes (helper lanes included); scales 3, 2.5 then 9, 7; 4 states.
    static const u32 kScales[2][4] = {{0x40400000u, 0xBF800000u, 0x40200000u, 0xBF400000u}, {0x41100000u, 0, 0x40E00000u, 0}};
    const u32 kMipStates[4] = {state(0, 0, 0, 0, ALEVELS), state(1, 0, 0, 1, ALEVELS), state(1, 2, 2, 0, ALEVELS), state(0, 1, 1, 1, ALEVELS)};
    for (int sc = 0; sc < 2; ++sc) {
        const u32 c[8] = {kScales[sc][0], kScales[sc][1], kScales[sc][2], kScales[sc][3], 0, 0, 0, 0};
        for (int k = 0; k < 4; ++k) {
            const u32 t[4] = {texture_word(3, kMipStates[k]), PVG_NO_TEXTURE, PVG_NO_TEXTURE, PVG_NO_TEXTURE};
            hashes[4 * sc + k] = render(&b, "image_sample (perspective) : ", 2, N, t, c);
        }
    }
    report_hash("image_sample, LOD implicite (perspective, 2 echelles x 4 etats) : ", fnv_step(FNV_START, hashes, sizeof(u64) * 8));

    // gfx_ps_mip_bias: image_sample_b of texture B (slot 1) at s = 2u, t = 2v with the bias c4.
    static const u32 kBiases[3] = {0xBFC00000u, 0x3F400000u, 0x40100000u};  // -1.5, 0.75, 2.25
    const u32 kBiasStates[2] = {state(1, 0, 0, 1, BLEVELS), state(0, 2, 0, 0, BLEVELS)};
    for (int k = 0; k < 3; ++k) {
        const u32 c[8] = {0x40000000u, 0, 0x40000000u, 0, kBiases[k], 0, 0, 0};
        for (int m = 0; m < 2; ++m) {
            const u32 t[4] = {PVG_NO_TEXTURE, texture_word(4, kBiasStates[m]), PVG_NO_TEXTURE, PVG_NO_TEXTURE};
            hashes[2 * k + m] = render(&b, "image_sample_b : ", 3, N, t, c);
        }
    }
    report_hash("image_sample_b (biais -1.5, 0.75, 2.25 x 2 etats) : ", fnv_step(FNV_START, hashes, sizeof(u64) * 6));

    // gfx_ps_sample_uv: image_sample_l of texture A (slot 1, LOD c4) and image_sample_lz of texture B (slot 2).
    static const u32 kLods[2] = {0x3F19999Au, 0x4019999Au};  // 0.6, 2.4
    for (int k = 0; k < 2; ++k) {
        const u32 c[8] = {0x40400000u, 0xBF800000u, 0x40200000u, 0xBF400000u, kLods[k], 0, 0, 0};  // 3, -1, 2.5, -0.75
        const u32 t[4] = {PVG_NO_TEXTURE, texture_word(3, state(1, 0, 2, 1, ALEVELS)), texture_word(4, state(0, 2, 1, 0, BLEVELS)),
                          PVG_NO_TEXTURE};
        hashes[k] = render(&b, "image_sample_l / _lz : ", 4, N, t, c);
    }
    report_hash("image_sample_l et image_sample_lz (LOD 0.6 et 2.4) : ", fnv_step(FNV_START, hashes, sizeof(u64) * 2));

    // Exact thresholds of the nearest level: the square again, u = (x + 1) / 2 (u = the pixel's x / 64 exactly, helper
    // lanes included), v = 0; gfx_ps_mip_bias at s = 4u, t = 0.25 on texture B (16 x 8): level of detail 0 exactly
    // on every quad, so d = the bias, 0.5, 1.5, 2.5 and 3.5: the finer level (docs/gpu-rdna.md section 15.3).
    for (int k = 0; k < 6; ++k) {
        volatile float* p = vb + 12 * k;
        p[0] = corners[k][0];
        p[1] = corners[k][1];
        p[2] = 0.5f;
        p[3] = 1.0f;
        for (int c = 4; c < 8; ++c) p[c] = 1.0f;
        p[8] = corners[k][0] > 0.0f ? 1.0f : 0.0f;
        p[9] = 0.0f;
        p[10] = 0.0f;
        p[11] = 0.0f;
    }
    pvg_transfer(&b, PVG_UPLOAD, 1, 0, 0, 12, 6, vb, 48);
    static const u32 kThresholds[4] = {0x3F000000u, 0x3FC00000u, 0x40200000u, 0x40600000u};  // 0.5, 1.5, 2.5, 3.5
    const u32 kThresholdStates[2] = {state(0, 0, 0, 0, BLEVELS), state(1, 2, 2, 0, BLEVELS)};
    for (int k = 0; k < 4; ++k) {
        const u32 c[8] = {0x40800000u, 0, 0, 0x3E800000u, kThresholds[k], 0, 0, 0};  // 4, 0, 0, 0.25
        for (int m = 0; m < 2; ++m) {
            const u32 t[4] = {PVG_NO_TEXTURE, texture_word(4, kThresholdStates[m]), PVG_NO_TEXTURE, PVG_NO_TEXTURE};
            hashes[2 * k + m] = render(&b, "seuils : ", 3, 6, t, c);
        }
    }
    report_hash("seuils du niveau le plus proche (biais 0.5 a 3.5 x 2 etats) : ", fnv_step(FNV_START, hashes, sizeof(u64) * 8));

    // Refusals.
    const u32 c0[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    const u32 bad[3] = {texture_word(3, state(0, 0, 0, 0, 3)), texture_word(5, state(0, 0, 0, 0, 5)),
                        texture_word(3, state(0, 0, 0, 0, ALEVELS)) | 1u << 18};
    const char* const labels[3] = {"3 niveaux dans les 47 lignes de la surface : ", "5 niveaux pour un niveau 0 de 4 x 4 : ",
                                   "bits 31 a 18 : "};
    for (int k = 0; k < 3; ++k) {
        const u32 t[4] = {bad[k], PVG_NO_TEXTURE, PVG_NO_TEXTURE, PVG_NO_TEXTURE};
        draw(&b, 1, 6, t, c0);
        report(labels[k], pvg_submit(&b));
    }
    ps5v_exit(0);
}
