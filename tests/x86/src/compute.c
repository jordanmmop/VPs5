// Shaders de calcul RDNA 2 (v0.11) : tampons, memoire partagee (LDS), barrieres
// et operations entre les voies d'une vague. Code machine gfx1030 de shaders
// ecrits pour le projet en LLVM IR (tests/rdna/cs_*.ll) et compiles par le backend
// AMDGPU libre de LLVM : charge par LOAD_RDNA_CS, lance par DISPATCH_RDNA sur des
// surfaces vues comme des tampons de mots. Ce ne sont pas des shaders PS5.
// Les tampons relus sont recalcules independamment en Python a partir des
// sources (scripts/x86-test-outputs.py compute).
#include "ps5v_gpu.h"
#include "rdna_compute.h"

static u32 words[16384];
static u32 data[4096];
static u32 out[4096];
static u32 heat[1024];
static u32 zeros[4096];
static u32 fill[768];  // initial content of the packed odd values (uploads read memory at submission)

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

static void load_cs(pvg_buffer* b, u32 id, u32 flags, const u32* program, u32 count) {
    pvg_header(b, PVG_LOAD_RDNA_CS, 2 + count);
    pvg_word(b, id);
    pvg_word(b, flags);
    for (u32 i = 0; i < count; ++i) pvg_word(b, program[i]);
}

static void dispatch(pvg_buffer* b, u32 program, u32 gx, u32 gy, u32 gz, const u32 size[3], u32 b0, u32 b1, u32 b2, u32 b3) {
    pvg_header(b, PVG_DISPATCH_RDNA, 11);
    pvg_word(b, program);
    pvg_word(b, gx);
    pvg_word(b, gy);
    pvg_word(b, gz);
    for (int k = 0; k < 3; ++k) pvg_word(b, size[k]);
    pvg_word(b, b0);
    pvg_word(b, b1);
    pvg_word(b, b2);
    pvg_word(b, b3);
}

// A buffer of `count` words = surface `id` of 64 words per row (count multiple of 64), or of `count` x 1.
static void buffer(pvg_buffer* b, u32 id, const u32* w, u32 count) {
    const u32 width = count >= 64 ? 64 : count, rows = count / width;
    pvg_create(b, id, width, rows);
    pvg_transfer(b, PVG_UPLOAD, id, 0, 0, width, rows, w, width * 4);
}

// Reads buffer `id` back (count words) and prints the hash of its bytes.
static void read_back(pvg_buffer* b, const char* label, u32 id, u32 count) {
    const u32 width = count >= 64 ? 64 : count, rows = count / width;
    pvg_transfer(b, PVG_DOWNLOAD, id, 0, 0, width, rows, out, width * 4);
    const i64 r = pvg_submit(b);
    if (r != 0) {
        report(label, r);
        return;
    }
    ps5v_puts(label);
    ps5v_print_u64(fnv_step(FNV_START, out, (u64)count * 4));
    ps5v_putchar('\n');
}

static u32 f2u(float f) {
    union {
        float f;
        u32 u;
    } c = {f};
    return c.u;
}

void _start(void) {
    pvg_buffer b = {words, 0, 16384};
    u64 s = 0x5EED0C0DE11ULL;
    for (int i = 0; i < 4096; ++i) {
        const u32 lo = (u32)next(&s);
        const u32 hi = (u32)(next(&s) << 17);
        data[i] = lo ^ hi;
    }
    for (int i = 0; i < 1024; ++i) heat[i] = f2u((float)(int)(next(&s) % 20001) / 100.0f - 100.0f);
    const u32 k_reduce[4] = {37, 0, 0, 0}, dims[4] = {64, 64, 0, 0}, k_heat[4] = {1024, f2u(0.2f), 0, 0};
    buffer(&b, 0, data, 4096);
    buffer(&b, 3, k_reduce, 4);
    buffer(&b, 4, dims, 4);
    buffer(&b, 5, k_heat, 4);
    for (int i = 0; i < 768; ++i) fill[i] = 0x55555555u;
    buffer(&b, 1, zeros, 64);
    buffer(&b, 2, zeros, 4096);
    buffer(&b, 6, zeros, 4096);
    buffer(&b, 7, zeros, 256);
    buffer(&b, 8, zeros, 3072);
    buffer(&b, 9, fill, 768);
    buffer(&b, 10, heat, 1024);
    buffer(&b, 11, heat, 1024);
    load_cs(&b, 0, rdna_cs_reduce_flags, rdna_cs_reduce, sizeof(rdna_cs_reduce) / 4);
    load_cs(&b, 1, rdna_cs_scan_flags, rdna_cs_scan, sizeof(rdna_cs_scan) / 4);
    load_cs(&b, 2, rdna_cs_transpose_flags, rdna_cs_transpose, sizeof(rdna_cs_transpose) / 4);
    load_cs(&b, 3, rdna_cs_histogram_flags, rdna_cs_histogram, sizeof(rdna_cs_histogram) / 4);
    load_cs(&b, 4, rdna_cs_wave_flags, rdna_cs_wave, sizeof(rdna_cs_wave) / 4);
    load_cs(&b, 5, rdna_cs_heat_flags, rdna_cs_heat, sizeof(rdna_cs_heat) / 4);
    report("creation et chargement : ", pvg_submit(&b));

    // 1. Reduction de 64 groupes de 64 mots (LDS, barrieres entre 2 vagues), coefficient lu par s_buffer_load.
    dispatch(&b, 0, 64, 1, 1, rdna_cs_reduce_group, 0, 1, PVG_NO_BUFFER, 3);
    read_back(&b, "reduction (64 groupes x 64 mots) : ", 1, 64);
    // 2. Somme prefixe de 32 groupes de 128 mots (4 vagues, 7 barrieres).
    dispatch(&b, 1, 32, 1, 1, rdna_cs_scan_group, 0, 2, PVG_NO_BUFFER, PVG_NO_BUFFER);
    read_back(&b, "somme prefixe (32 groupes x 128 mots) : ", 2, 4096);
    // 3. Transposition de la matrice 64 x 64 par tuiles 8 x 8 (groupes a deux dimensions).
    dispatch(&b, 2, 8, 8, 1, rdna_cs_transpose_group, 0, 6, PVG_NO_BUFFER, 4);
    read_back(&b, "transposition 64 x 64 : ", 6, 4096);
    // 4. Histogramme des 16384 octets (atomiques LDS puis atomiques de tampon).
    dispatch(&b, 3, 16, 1, 1, rdna_cs_histogram_group, 0, 7, PVG_NO_BUFFER, PVG_NO_BUFFER);
    read_back(&b, "histogramme (256 classes) : ", 7, 256);
    // 5. Operations entre voies sur 24 vagues : DPP, v_readlane, v_permlanex16, ballot / v_mbcnt, swizzle...
    dispatch(&b, 4, 24, 1, 1, rdna_cs_wave_group, 0, 8, 9, PVG_NO_BUFFER);
    read_back(&b, "operations de vague (24 x 32 voies) : ", 8, 3072);
    read_back(&b, "valeurs impaires tassees : ", 9, 768);
    // 6. Equation de la chaleur : 40 pas en alternant deux tampons, dans une seule soumission.
    for (int step = 0; step < 40; ++step) {
        const u32 from = step % 2 ? 11 : 10, to = step % 2 ? 10 : 11;
        dispatch(&b, 5, 16, 1, 1, rdna_cs_heat_group, from, to, PVG_NO_BUFFER, 5);
    }
    read_back(&b, "chaleur (40 pas, 1024 flottants) : ", 10, 1024);

    // 7. Refus explicites.
    static const u32 group64[3] = {64, 1, 1}, group2048[3] = {64, 32, 1};
    dispatch(&b, 4, 1, 1, 1, group64, 0, 8, 9, PVG_NO_BUFFER);
    report("operations entre voies dans un groupe de 2 vagues : ", pvg_submit(&b));
    dispatch(&b, 0, 1, 1, 1, group2048, 0, 1, PVG_NO_BUFFER, 3);
    report("groupe de 2048 fils : ", pvg_submit(&b));
    pvg_header(&b, PVG_LOAD_RDNA, 2 + sizeof(rdna_cs_reduce) / 4);
    pvg_word(&b, 9);
    pvg_word(&b, 0);
    for (u32 i = 0; i < sizeof(rdna_cs_reduce) / 4; ++i) pvg_word(&b, rdna_cs_reduce[i]);
    report("shader de calcul charge comme shader de pixels : ", pvg_submit(&b));
    const u32 none[4] = {PVG_NO_TEXTURE, PVG_NO_TEXTURE, PVG_NO_TEXTURE, PVG_NO_TEXTURE};
    const u32 zero[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    static const pvg_vertex tri[3] = {{0, 0, 0}, {64 * 16, 0, 0}, {0, 16, 0}};
    pvg_draw_program(&b, 1, 0, none, zero, 3, tri);
    report("shader de calcul dessine : ", pvg_submit(&b));
    ps5v_exit(0);
}
