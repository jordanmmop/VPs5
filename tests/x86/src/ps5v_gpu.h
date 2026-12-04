// Commandes graphiques experimentales de PS5 Virtual (ABI de test v3, appel 16).
// Format PVG INVENTE pour le projet (src/gpu/GpuCommands.h, docs/gpu-commands.md) :
// CE N'EST PAS l'interface du GPU de la PS5.
//   gpu_submit(adresse, octets) -> 0, ou code d'erreur (-22 paquet invalide,
//   -14 adresse invalide, -12 memoire des surfaces epuisee, -38 pas de processeur).
#pragma once

#include "ps5v_system.h"

enum { PVG_NOP = 0, PVG_CREATE_SURFACE = 1, PVG_CLEAR = 2, PVG_COPY = 3, PVG_UPLOAD = 4, PVG_DOWNLOAD = 5, PVG_DRAW = 6,
       PVG_LOAD_PROGRAM = 7, PVG_DRAW_PROGRAM = 8, PVG_PRESENT = 9, PVG_LOAD_RDNA = 10, PVG_LOAD_RDNA_CS = 11,
       PVG_DISPATCH_RDNA = 12, PVG_LOAD_RDNA_VS = 13, PVG_LOAD_RDNA_PS = 14, PVG_DRAW_RDNA = 15, PVG_DRAW_RDNA_3D = 16,
       PVG_DRAW_RDNA_MRT = 17 };
#define PVG_NO_BUFFER 0xFFFFFFFFu
// Etat de DRAW_RDNA_3D (v0.13) : indices 32 bits, test et ecriture de profondeur, comparaison
// (numerotation VkCompareOp, bits 6..4), melange avec l'alpha exporte.
#define PVG_3D_INDEX32 0x1u
#define PVG_3D_DEPTH_TEST 0x2u
#define PVG_3D_DEPTH_WRITE 0x4u
#define PVG_3D_COMPARE(op) ((u32)(op) << 4)
#define PVG_3D_BLEND 0x100u
// v0.14 (aussi DRAW_RDNA_MRT, 31 mots : cibles 0 a 7 puis les champs de DRAW_RDNA_3D) : elimination
// des faces avant, arriere, face avant dans le sens horaire (VkCullModeFlags, VkFrontFace).
#define PVG_3D_CULL_FRONT 0x200u
#define PVG_3D_CULL_BACK 0x400u
#define PVG_3D_FRONT_CLOCKWISE 0x800u
enum { PVG_NEVER = 0, PVG_LESS = 1, PVG_EQUAL = 2, PVG_LESS_OR_EQUAL = 3, PVG_GREATER = 4, PVG_NOT_EQUAL = 5,
       PVG_GREATER_OR_EQUAL = 6, PVG_ALWAYS = 7 };
#define PVG_NO_TEXTURE 0xFFFFFFFFu

// Shaders de pixels (v0.9) : jeu d'instructions PVS INVENTE pour le projet
// (src/gpu/ShaderIsa.h, docs/gpu-shaders.md). Deux mots par instruction :
// [opcode:8 | d:8 | a:8 | b:8] [immediat:32] ; b = PVS_IMM : l'immediat est le 2e operande.
enum {
    PVS_NOP = 0x00, PVS_MOVI = 0x01, PVS_MOV = 0x02,
    PVS_IADD = 0x10, PVS_ISUB = 0x11, PVS_IMUL = 0x12, PVS_IAND = 0x13, PVS_IOR = 0x14, PVS_IXOR = 0x15,
    PVS_SHL = 0x16, PVS_SHR = 0x17, PVS_SAR = 0x18, PVS_IMIN = 0x19, PVS_IMAX = 0x1A, PVS_UDIV = 0x1B,
    PVS_UREM = 0x1C, PVS_ILT = 0x1D, PVS_ULT = 0x1E, PVS_IEQ = 0x1F, PVS_SEL = 0x20,
    PVS_FADD = 0x30, PVS_FSUB = 0x31, PVS_FMUL = 0x32, PVS_FDIV = 0x33, PVS_FMIN = 0x34, PVS_FMAX = 0x35,
    PVS_FLT = 0x36, PVS_FEQ = 0x37, PVS_FSQRT = 0x38, PVS_FFLOOR = 0x39, PVS_FABS = 0x3A, PVS_ITOF = 0x3B,
    PVS_FTOI = 0x3C, PVS_TEX = 0x40, PVS_TEXF = 0x41, PVS_UNPF = 0x42, PVS_OUT = 0x50, PVS_OUTF = 0x51,
    PVS_DISCARD = 0x52, PVS_REP = 0x60, PVS_ENDREP = 0x61,
    PVS_IF = 0x62, PVS_ELSE = 0x63, PVS_ENDIF = 0x64, PVS_LOOP = 0x65, PVS_BREAK = 0x66, PVS_ENDLOOP = 0x67,
};
#define PVS_IMM 0xFFu
enum { PVG_FLAT = 0, PVG_SMOOTH = 1 };

// Sommet : x, y en 1/16 de pixel (y vers le bas), couleur R, G, B, A.
typedef struct {
    int x, y;
    u32 rgba;
} pvg_vertex;

typedef struct {
    u32* words;
    u32 count;
    u32 capacity;
} pvg_buffer;

static inline u32 pvg_rgba(u32 r, u32 g, u32 b, u32 a) { return r | g << 8 | b << 16 | a << 24; }

static inline void pvg_word(pvg_buffer* b, u32 w) {
    if (b->count < b->capacity) b->words[b->count] = w;
    ++b->count;
}
static inline void pvg_header(pvg_buffer* b, u32 opcode, u32 words) { pvg_word(b, opcode << 24 | words); }

static inline void pvg_create(pvg_buffer* b, u32 id, u32 w, u32 h) {
    pvg_header(b, PVG_CREATE_SURFACE, 3);
    pvg_word(b, id);
    pvg_word(b, w);
    pvg_word(b, h);
}
static inline void pvg_clear(pvg_buffer* b, u32 id, u32 x, u32 y, u32 w, u32 h, u32 rgba) {
    pvg_header(b, PVG_CLEAR, 6);
    pvg_word(b, id);
    pvg_word(b, x);
    pvg_word(b, y);
    pvg_word(b, w);
    pvg_word(b, h);
    pvg_word(b, rgba);
}
static inline void pvg_copy(pvg_buffer* b, u32 src, u32 x, u32 y, u32 w, u32 h, u32 dst, u32 dx, u32 dy) {
    pvg_header(b, PVG_COPY, 8);
    pvg_word(b, src);
    pvg_word(b, x);
    pvg_word(b, y);
    pvg_word(b, w);
    pvg_word(b, h);
    pvg_word(b, dst);
    pvg_word(b, dx);
    pvg_word(b, dy);
}
static inline void pvg_transfer(pvg_buffer* b, u32 opcode, u32 id, u32 x, u32 y, u32 w, u32 h, const void* pixels, u32 stride) {
    pvg_header(b, opcode, 8);
    pvg_word(b, id);
    pvg_word(b, x);
    pvg_word(b, y);
    pvg_word(b, w);
    pvg_word(b, h);
    pvg_word(b, (u32)(u64)pixels);
    pvg_word(b, (u32)((u64)pixels >> 32));
    pvg_word(b, stride);
}
static inline void pvg_draw(pvg_buffer* b, u32 id, u32 shading, u32 count, const pvg_vertex* v) {
    pvg_header(b, PVG_DRAW, 5);
    pvg_word(b, id);
    pvg_word(b, shading);
    pvg_word(b, count);
    pvg_word(b, (u32)(u64)v);
    pvg_word(b, (u32)((u64)v >> 32));
}

typedef struct {
    u32* words;
    u32 count;  // words written (2 per instruction)
} pvs_program;

static inline void pvs(pvs_program* p, u32 op, u32 d, u32 a, u32 b, u32 imm) {
    p->words[p->count++] = op << 24 | d << 16 | a << 8 | b;
    p->words[p->count++] = imm;
}

static inline void pvg_load_program(pvg_buffer* b, u32 id, const pvs_program* p) {
    pvg_header(b, PVG_LOAD_PROGRAM, 1 + p->count);
    pvg_word(b, id);
    for (u32 i = 0; i < p->count; ++i) pvg_word(b, p->words[i]);
}
// textures : surface de chaque emplacement 0..3 (ou PVG_NO_TEXTURE) ; constantes : r10..r17.
static inline void pvg_draw_program(pvg_buffer* b, u32 id, u32 program, const u32 textures[4], const u32 constants[8],
                                    u32 count, const pvg_vertex* v) {
    pvg_header(b, PVG_DRAW_PROGRAM, 17);
    pvg_word(b, id);
    pvg_word(b, program);
    for (int i = 0; i < 4; ++i) pvg_word(b, textures[i]);
    for (int i = 0; i < 8; ++i) pvg_word(b, constants[i]);
    pvg_word(b, count);
    pvg_word(b, (u32)(u64)v);
    pvg_word(b, (u32)((u64)v >> 32));
}
static inline void pvg_present(pvg_buffer* b, u32 id) {
    pvg_header(b, PVG_PRESENT, 1);
    pvg_word(b, id);
}

static inline i64 pvg_submit_raw(const void* words, u64 bytes) { return ps5v_syscall3(16, (i64)words, (i64)bytes, 0); }

// Soumet le tampon puis le vide (-22 si le tampon a deborde).
static inline i64 pvg_submit(pvg_buffer* b) {
    if (b->count > b->capacity) return -22;
    const i64 r = pvg_submit_raw(b->words, (u64)b->count * 4);
    b->count = 0;
    return r;
}
