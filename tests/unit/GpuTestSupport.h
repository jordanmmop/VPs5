#pragma once

// Helpers shared by the graphics command tests (GpuTest.cpp, ShaderTest.cpp).

#include <array>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <random>
#include <span>
#include <vector>

#include "gpu/CommandProcessor.h"

namespace ps5v::gpu::test {

// 32-bit random numbers (std::mt19937 returns unsigned long on some platforms).
struct Rng {
    std::mt19937 engine;
    explicit Rng(uint32_t seed) : engine(seed) {}
    uint32_t operator()() { return static_cast<uint32_t>(engine()); }
};

// Guest memory for the tests: one zero-filled region at kBase.
constexpr uint64_t kBase = 0x10000;
struct FakeGuest {
    std::vector<uint8_t> bytes = std::vector<uint8_t>(16 << 20, 0);
    GuestAccess access() {
        return {[this](uint64_t a, std::span<uint8_t> out) {
                    if (a < kBase || a - kBase + out.size() > bytes.size()) return false;
                    std::memcpy(out.data(), bytes.data() + (a - kBase), out.size());
                    return true;
                },
                [this](uint64_t a, std::span<const uint8_t> in) {
                    if (a < kBase || a - kBase + in.size() > bytes.size()) return false;
                    std::memcpy(bytes.data() + (a - kBase), in.data(), in.size());
                    return true;
                }};
    }
    // Places data in guest memory, returns its address.
    uint64_t put(const void* data, std::size_t n) {
        const uint64_t at = kBase + used;
        std::memcpy(bytes.data() + used, data, n);
        used += (n + 15) & ~std::size_t{15};
        return at;
    }
    std::size_t used = 0;
};

struct Builder {
    std::vector<uint32_t> w;
    Builder& raw(std::initializer_list<uint32_t> v) {
        w.insert(w.end(), v);
        return *this;
    }
    Builder& create(uint32_t id, uint32_t width, uint32_t height) { return raw({header(op::CreateSurface, 3), id, width, height}); }
    Builder& clear(uint32_t id, Rect r, uint32_t rgba) { return raw({header(op::Clear, 6), id, r.x, r.y, r.w, r.h, rgba}); }
    Builder& copy(uint32_t src, Rect r, uint32_t dst, uint32_t dx, uint32_t dy) {
        return raw({header(op::Copy, 8), src, r.x, r.y, r.w, r.h, dst, dx, dy});
    }
    Builder& transfer(uint8_t opcode, uint32_t id, Rect r, uint64_t address, uint32_t stride) {
        return raw({header(opcode, 8), id, r.x, r.y, r.w, r.h, static_cast<uint32_t>(address),
                    static_cast<uint32_t>(address >> 32), stride});
    }
    Builder& draw(uint32_t id, uint32_t shading, uint32_t count, uint64_t address) {
        return raw({header(op::Draw, 5), id, shading, count, static_cast<uint32_t>(address), static_cast<uint32_t>(address >> 32)});
    }
    Builder& loadProgram(uint32_t id, const std::vector<uint32_t>& code) {
        raw({header(op::LoadProgram, static_cast<uint32_t>(1 + code.size())), id});
        w.insert(w.end(), code.begin(), code.end());
        return *this;
    }
    Builder& drawProgram(uint32_t surface, uint32_t program, std::array<uint32_t, 4> textures,
                         std::array<uint32_t, 8> constants, uint32_t count, uint64_t address) {
        raw({header(op::DrawProgram, 17), surface, program});
        w.insert(w.end(), textures.begin(), textures.end());
        w.insert(w.end(), constants.begin(), constants.end());
        return raw({count, static_cast<uint32_t>(address), static_cast<uint32_t>(address >> 32)});
    }
    Builder& present(uint32_t id) { return raw({header(op::Present, 1), id}); }
};

inline int64_t submit(CommandProcessor& p, FakeGuest& g, const Builder& b) {
    const uint64_t at = g.put(b.w.data(), b.w.size() * 4);
    return p.submit(g.access(), at, b.w.size() * 4);
}

}  // namespace ps5v::gpu::test
