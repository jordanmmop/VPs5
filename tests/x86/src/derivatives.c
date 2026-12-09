// Derivees dans les shaders de pixels (v0.17) : echanges de valeurs entre les voies
// d'un quad 2 x 2, DPP quad_perm en mode quad entier (les derivees fines et
// grossieres telles que LLVM les ecrit) et en mode exact, ds_swizzle_b32 en mode quad
// (une voie inactive lue donne 0), puis image_sample_d (derivees donnees). Un carre
// couvrant la cible et des triangles en perspective qui debordent de la cible :
// gfx_ps_deriv sur 4 cibles (DRAW_RDNA_MRT : decoupage au volume de vue, sans bande de
// garde), gfx_ps_swizzle, gfx_ps_grad (derivees constantes a 3 niveaux de detail x 4
// etats, puis derivees fines x 4 etats) ; puis 3 refus. Shaders du projet compiles par
// LLVM (tests/rdna/gfx_vs_basic.ll, gfx_ps_deriv.ll, gfx_ps_swizzle.ll,
// gfx_ps_grad.ll), pas des shaders PS5. Les images sont recalculees independamment en
// Python (scripts/x86-test-outputs.py derivatives).
#include "ps5v_gpu.h"
#include "rdna_graphics.h"

enum { W = 64, H = 48, TRIANGLES = 24, N = 3 * TRIANGLES };
enum { AW = 32, AH = 24, ALEVELS = 6, ACHAIN = 47 };  // texture A: 24 + 12 + 6 + 3 + 1 + 1 rows
static u32 words[16384];
static float vb[N * 12];
static u32 pixels[W * H];
static u32 texA[AW * ACHAIN];
static u64 hashes[16];
static const u32 kTargets[8] = {0, 5, 6, 7, PVG_NO_BUFFER, PVG_NO_BUFFER, PVG_NO_BUFFER, PVG_NO_BUFFER};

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

// Sampler state: bit 0 bilinear, bits 2..1 addressing of u, bits 4..3 of v (0 repeat, 1 clamp to edge, 2 mirrored
// repeat), bit 5 linear between levels, bits 9..6 levels - 1. Texture word: surface | state << 8.
static u32 state(u32 bilinear, u32 au, u32 av, u32 mip_linear, u32 levels) {
    return bilinear | au << 1 | av << 3 | mip_linear << 5 | (levels - 1) << 6;
}

// DRAW_RDNA on surface 0: vertex shader 0, vertex buffer = surface 1, matrix = surface 2.
static void draw(pvg_buffer* b, u32 ps, u32 count, u32 texture, const u32 constants[8]) {
    pvg_header(b, PVG_DRAW_RDNA, 20);
    pvg_word(b, 0);
    pvg_word(b, 0);
    pvg_word(b, ps);
    pvg_word(b, count);
    pvg_word(b, 1);
    pvg_word(b, 2);
    pvg_word(b, PVG_NO_BUFFER);
    pvg_word(b, PVG_NO_BUFFER);
    pvg_word(b, texture);
    for (int k = 0; k < 3; ++k) pvg_word(b, PVG_NO_TEXTURE);
    for (int k = 0; k < 8; ++k) pvg_word(b, constants[k]);
}

// Clears, draws, reads surface 0 back; returns the hash of its pixels (0 and the error printed if refused).
static u64 render(pvg_buffer* b, const char* label, u32 ps, u32 count, u32 texture, const u32 constants[8]) {
    pvg_clear(b, 0, 0, 0, W, H, 0xFF302010u);
    draw(b, ps, count, texture, constants);
    pvg_transfer(b, PVG_DOWNLOAD, 0, 0, 0, W, H, pixels, W * 4);
    const i64 r = pvg_submit(b);
    if (r != 0) {
        report(label, r);
        return 0;
    }
    return fnv_step(FNV_START, pixels, sizeof(pixels));
}

// gfx_ps_deriv with DRAW_RDNA_MRT on the targets 0, 5, 6, 7 (no depth, no indices, state 0), cleared first; one
// hash over the 4 targets read back in that order.
static u64 render_deriv(pvg_buffer* b, u32 count, const u32 constants[8]) {
    for (int k = 0; k < 4; ++k) pvg_clear(b, kTargets[k], 0, 0, W, H, 0xFF302010u);
    pvg_header(b, PVG_DRAW_RDNA_MRT, 31);
    for (int k = 0; k < 8; ++k) pvg_word(b, kTargets[k]);
    pvg_word(b, PVG_NO_BUFFER);  // depth
    pvg_word(b, 0);
    pvg_word(b, 1);
    pvg_word(b, count);
    pvg_word(b, PVG_NO_BUFFER);  // vertices 0 .. count - 1
    pvg_word(b, 0);
    pvg_word(b, 0);
    pvg_word(b, 1);
    pvg_word(b, 2);
    pvg_word(b, PVG_NO_BUFFER);
    pvg_word(b, PVG_NO_BUFFER);
    for (int k = 0; k < 4; ++k) pvg_word(b, PVG_NO_TEXTURE);
    for (int k = 0; k < 8; ++k) pvg_word(b, constants[k]);
    u64 h = FNV_START;
    for (int k = 0; k < 4; ++k) {
        pvg_transfer(b, PVG_DOWNLOAD, kTargets[k], 0, 0, W, H, pixels, W * 4);
        const i64 r = pvg_submit(b);
        if (r != 0) {
            report("derivees : ", r);
            return 0;
        }
        h = fnv_step(h, pixels, sizeof(pixels));
    }
    return h;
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

// Hand-written pixel shaders refused by LOAD_RDNA_PS (gfx1030 encodings, llvm-mc): an exchange across the quads,
// a branch beside a quad exchange, a DPP quad_perm on part of the rows. Each exports v1 to mrt0.
static const u32 kRowShl[5] = {0x7E0202FAu, 0xFF010100u, 0xF800180Fu, 0x01010101u, 0xBF810000u};  // v_mov_b32_dpp row_shl:1
static const u32 kBranch[7] = {0x7E0202FAu, 0xFF00B100u, 0xBF880001u, 0x7E0202F2u,              // quad_perm, s_cbranch_execz
                               0xF800180Fu, 0x01010101u, 0xBF810000u};
static const u32 kRowMask[5] = {0x7E0202FAu, 0xEF00B100u, 0xF800180Fu, 0x01010101u, 0xBF810000u};  // quad_perm row_mask:0xe

void _start(void) {
    pvg_buffer b = {words, 0, 16384};
    u64 s = 0x3A7B0017DE21ULL;
    chain(texA, AW, AH, ALEVELS, &s);
    pvg_create(&b, 0, W, H);
    pvg_create(&b, 1, 12, N);
    pvg_create(&b, 2, 16, 1);
    pvg_create(&b, 3, AW, ACHAIN);
    pvg_create(&b, 5, W, H);
    pvg_create(&b, 6, W, H);
    pvg_create(&b, 7, W, H);
    pvg_transfer(&b, PVG_UPLOAD, 3, 0, 0, AW, ACHAIN, texA, AW * 4);
    load(&b, PVG_LOAD_RDNA_VS, 0, rdna_gfx_vs_basic_flags, rdna_gfx_vs_basic, sizeof(rdna_gfx_vs_basic) / 4);
    load(&b, PVG_LOAD_RDNA_PS, 1, rdna_gfx_ps_deriv_flags, rdna_gfx_ps_deriv, sizeof(rdna_gfx_ps_deriv) / 4);
    load(&b, PVG_LOAD_RDNA_PS, 2, rdna_gfx_ps_swizzle_flags, rdna_gfx_ps_swizzle, sizeof(rdna_gfx_ps_swizzle) / 4);
    load(&b, PVG_LOAD_RDNA_PS, 3, rdna_gfx_ps_grad_flags, rdna_gfx_ps_grad, sizeof(rdna_gfx_ps_grad) / 4);
    report("chargement : ", pvg_submit(&b));

    // The square covering the target (two triangles): f = (x x) / 64 + y / 32 from the pixel centre; its fine
    // derivatives, and the coarse ones of u interpolated (random at the corners: one plane per triangle).
    static const float corners[6][2] = {{-1, -1}, {1, -1}, {-1, 1}, {1, -1}, {1, 1}, {-1, 1}};
    for (int k = 0; k < 6; ++k) vertex(k, corners[k][0], corners[k][1], 1.0f, &s);
    pvg_transfer(&b, PVG_UPLOAD, 1, 0, 0, 12, 6, vb, 48);
    const u32 square[8] = {0x3C800000u, 0x3D000000u, 0, 0, 0, 0, 0, 0};  // 1/64, 1/32
    report_hash("derivees fines et grossieres, carre (4 cibles) : ", render_deriv(&b, 6, square));

    // Triangles on the 1/16-pixel grid in perspective (w = 0.5 to 4), beyond the target too.
    for (int v = 0; v < N; ++v) {
        const float xs = (float)((int)(next(&s) % (96 * 16)) - 16 * 16) / 16.0f;
        const float ys = (float)((int)(next(&s) % (72 * 16)) - 12 * 16) / 16.0f;
        float w = 0.5f;
        for (u64 k = next(&s) % 4; k > 0; --k) w *= 2.0f;
        vertex(v, xs / 32.0f - 1.0f, ys / 24.0f - 1.0f, w, &s);
    }
    pvg_transfer(&b, PVG_UPLOAD, 1, 0, 0, 12, N, vb, 48);
    const u32 persp[8] = {0x40466666u, 0xBF333333u, 0, 0, 0, 0, 0, 0};  // 3.1, -0.7
    report_hash("derivees fines et grossieres, perspective (4 cibles, decoupage) : ", render_deriv(&b, N, persp));
    // Targets 1 to 3 cleared with the next submission (the comparison mode then sees the draws that follow alone).
    for (int k = 1; k < 4; ++k) pvg_clear(&b, kTargets[k], 0, 0, W, H, 0xFF302010u);

    // gfx_ps_swizzle in exact mode: n = 1 + (x mod 16) + 16 (y mod 8) read from the other lanes of the quad; c0 = 200
    // kept by the DPP without bound_ctrl when the lane read is not covered.
    const u32 swz[8] = {200, 0, 0, 0, 0, 0, 0, 0};
    report_hash("ds_swizzle et DPP en mode exact (perspective) : ", render(&b, "ds_swizzle : ", 2, N, PVG_NO_TEXTURE, swz));

    // gfx_ps_grad: s = 3u - 1, t = 2.5v - 0.75; constant derivatives dsdx = c6, dtdy = c7 (c4 = c5 = 0) at 3 levels of
    // detail (0.4, 1.7, 3.2 along x; 0.9, 1.2, 4.6 along y, negative), then the fine derivatives (c4 = c5 = 1).
    static const u32 kGrads[3][2] = {{0x3D28E5A3u, 0xBD9F3CD5u}, {0x3DCFEFC6u, 0xBDC40B66u}, {0x3E93088Cu, 0xBF815755u}};
    const u32 kGradStates[4] = {state(0, 0, 0, 0, ALEVELS), state(1, 0, 0, 1, ALEVELS), state(1, 2, 2, 0, ALEVELS), state(0, 1, 1, 1, ALEVELS)};
    for (int g = 0; g < 3; ++g) {
        const u32 c[8] = {0x40400000u, 0xBF800000u, 0x40200000u, 0xBF400000u, 0, 0, kGrads[g][0], kGrads[g][1]};
        for (int k = 0; k < 4; ++k) hashes[4 * g + k] = render(&b, "image_sample_d : ", 3, N, 3u | kGradStates[k] << 8, c);
    }
    report_hash("image_sample_d, derivees constantes (3 niveaux de detail x 4 etats) : ", fnv_step(FNV_START, hashes, sizeof(u64) * 12));
    const u32 fine[8] = {0x40400000u, 0xBF800000u, 0x40200000u, 0xBF400000u, 0x3F800000u, 0x3F800000u, 0, 0};
    for (int k = 0; k < 4; ++k) hashes[k] = render(&b, "image_sample_d : ", 3, N, 3u | kGradStates[k] << 8, fine);
    report_hash("image_sample_d, derivees fines (4 etats) : ", fnv_step(FNV_START, hashes, sizeof(u64) * 4));

    // Refusals.
    load(&b, PVG_LOAD_RDNA_PS, 4, 0x2u << 16, kRowShl, 5);
    report("DPP row_shl dans un shader de pixels : ", pvg_submit(&b));
    load(&b, PVG_LOAD_RDNA_PS, 4, 0x2u << 16, kBranch, 7);
    report("branchement et echange dans un quad : ", pvg_submit(&b));
    load(&b, PVG_LOAD_RDNA_PS, 4, 0x2u << 16, kRowMask, 5);
    report("DPP quad_perm sur une partie des rangees : ", pvg_submit(&b));
    ps5v_exit(0);
}
