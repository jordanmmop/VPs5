// Commandes graphiques experimentales de PS5 Virtual (ABI de test v3, appel 16).
// Format PVG INVENTE pour le projet (src/gpu/GpuCommands.h, docs/gpu-commands.md) :
// CE N'EST PAS l'interface du GPU de la PS5.
//   gpu_submit(adresse, octets) -> 0, ou code d'erreur (-22 paquet invalide,
//   -14 adresse invalide, -12 memoire des surfaces epuisee, -38 pas de processeur).
#pragma once

#include "ps5v_system.h"

enum { PVG_NOP = 0, PVG_CREATE_SURFACE = 1, PVG_CLEAR = 2, PVG_COPY = 3, PVG_UPLOAD = 4, PVG_DOWNLOAD = 5, PVG_DRAW = 6 };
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

static inline i64 pvg_submit_raw(const void* words, u64 bytes) { return ps5v_syscall3(16, (i64)words, (i64)bytes, 0); }

// Soumet le tampon puis le vide (-22 si le tampon a deborde).
static inline i64 pvg_submit(pvg_buffer* b) {
    if (b->count > b->capacity) return -22;
    const i64 r = pvg_submit_raw(b->words, (u64)b->count * 4);
    b->count = 0;
    return r;
}
