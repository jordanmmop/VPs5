#include "gpu/CommandProcessor.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <chrono>
#include <cstring>
#include <format>
#include <thread>

#include "gpu/SoftwareGpu.h"
#include "gpu/VulkanGpu.h"

namespace ps5v::gpu {

std::string_view toString(Mode mode) {
    switch (mode) {
        case Mode::Reference: return "reference";
        case Mode::Vulkan: return "vulkan";
        case Mode::Compare: return "compare";
    }
    return "?";
}

Result<std::unique_ptr<CommandProcessor>> CommandProcessor::create(Mode mode) {
    std::unique_ptr<CommandProcessor> p(new CommandProcessor(mode));
    if (mode != Mode::Vulkan) p->reference_ = std::make_unique<SoftwareGpu>();
    if (mode != Mode::Reference) {
        auto v = VulkanGpu::create();
        if (!v) return Result<std::unique_ptr<CommandProcessor>>::fail("Vulkan indisponible pour les commandes graphiques : " + v.error());
        p->vulkan_ = std::move(v).value();
        p->report_.device = p->vulkan_->deviceName();
    }
    return Result<std::unique_ptr<CommandProcessor>>::ok(std::move(p));
}

CommandProcessor::CommandProcessor(Mode mode) : mode_(mode), surfaces_(kMaxSurfaces) { report_.mode = mode; }
CommandProcessor::~CommandProcessor() = default;

template <typename F>
void CommandProcessor::onBackends(F&& f) {
    using clock = std::chrono::steady_clock;
    if (reference_) {
        const auto t0 = clock::now();
        f(*reference_);
        report_.referenceSeconds += std::chrono::duration<double>(clock::now() - t0).count();
    }
    if (vulkan_) {
        const auto t0 = clock::now();
        f(static_cast<Backend&>(*vulkan_));
        report_.vulkanSeconds += std::chrono::duration<double>(clock::now() - t0).count();
    }
}

int64_t CommandProcessor::submit(const GuestAccess& guest, uint64_t address, uint64_t bytes) {
    std::lock_guard lock(mutex_);
    ++report_.submissions;
    std::string error;
    std::size_t at = 0;
    int64_t code = 0;
    if (bytes % 4 != 0 || bytes == 0 || bytes > kMaxSubmitBytes) {
        code = kErrInvalid;
        error = std::format("taille de tampon de commandes invalide ({} octets : multiple de 4, au plus {})", bytes,
                            kMaxSubmitBytes);
    } else {
        std::vector<uint32_t> words(bytes / 4);
        if (!guest.read(address, std::span<uint8_t>(reinterpret_cast<uint8_t*>(words.data()), bytes))) {
            code = kErrFault;
            error = std::format("tampon de commandes illisible a 0x{:X}", address);
        } else {
            try {
                code = execute(guest, words, error, at);
            } catch (const std::exception& e) {  // backend failure (device lost, out of memory...)
                code = kErrIo;
                error = std::string("echec du moteur graphique : ") + e.what();
            }
        }
    }
    if (code != 0) {
        ++report_.rejected;
        if (report_.errors.size() < 16) {
            report_.errors.push_back(std::format("soumission {}, octet {} : {}", report_.submissions, at * 4, error));
        }
    }
    if (mode_ == Mode::Compare) {
        try {
            compareAll();
        } catch (const std::exception& e) {
            if (report_.errors.size() < 16) report_.errors.push_back(std::string("comparaison impossible : ") + e.what());
        }
    }
    return code;
}

int64_t CommandProcessor::execute(const GuestAccess& guest, std::span<const uint32_t> w, std::string& error,
                                  std::size_t& at) {
    auto fail = [&error](int64_t code, std::string why) {
        error = std::move(why);
        return code;
    };
    auto surfaceOk = [this](uint32_t id) { return id < kMaxSurfaces && surfaces_[id].exists; };
    auto rectOk = [this](uint32_t id, const Rect& r) {
        const SurfaceState& s = surfaces_[id];
        return r.w >= 1 && r.h >= 1 && r.x < s.width && r.y < s.height && r.w <= s.width - r.x && r.h <= s.height - r.y;
    };
    auto address = [](uint32_t lo, uint32_t hi) { return (uint64_t{hi} << 32) | lo; };
    for (at = 0; at < w.size();) {
        const uint8_t opcode = static_cast<uint8_t>(w[at] >> 24);
        const uint32_t n = w[at] & 0xFFFFFF;
        if (n > w.size() - at - 1) {
            return fail(kErrInvalid, std::format("paquet {} tronque ({} mots annonces, {} disponibles)", opcodeName(opcode), n,
                                                 w.size() - at - 1));
        }
        const uint32_t* p = w.data() + at + 1;
        auto expect = [&](uint32_t count) { return n == count; };
        const std::string_view name = opcodeName(opcode);
        switch (opcode) {
            case op::Nop: break;
            case op::CreateSurface: {
                if (!expect(3)) return fail(kErrInvalid, std::format("{} : 3 mots attendus, {} recus", name, n));
                const uint32_t id = p[0], width = p[1], height = p[2];
                if (id >= kMaxSurfaces) return fail(kErrInvalid, std::format("surface {} hors limites (0 a {})", id, kMaxSurfaces - 1));
                if (surfaces_[id].exists) return fail(kErrInvalid, std::format("surface {} deja creee", id));
                if (width < 1 || height < 1 || width > kMaxDimension || height > kMaxDimension) {
                    return fail(kErrInvalid, std::format("taille de surface {}x{} invalide (1 a {})", width, height, kMaxDimension));
                }
                const uint64_t size = uint64_t{width} * height * 4;
                if (surfaceBytes_ + size > kMaxSurfaceBytes) {
                    return fail(kErrNoMemory, std::format("memoire des surfaces epuisee ({} octets au plus)", kMaxSurfaceBytes));
                }
                onBackends([&](Backend& b) { b.createSurface(id, width, height); });
                surfaces_[id] = {true, false, width, height, false};
                surfaceBytes_ += size;
                break;
            }
            case op::Clear: {
                if (!expect(6)) return fail(kErrInvalid, std::format("{} : 6 mots attendus, {} recus", name, n));
                const Rect r{p[1], p[2], p[3], p[4]};
                if (!surfaceOk(p[0])) return fail(kErrInvalid, std::format("{} : surface {} inexistante", name, p[0]));
                if (!rectOk(p[0], r)) return fail(kErrInvalid, std::format("{} : rectangle hors de la surface {}", name, p[0]));
                onBackends([&](Backend& b) { b.clear(p[0], r, p[5]); });
                break;
            }
            case op::Copy: {
                if (!expect(8)) return fail(kErrInvalid, std::format("{} : 8 mots attendus, {} recus", name, n));
                const uint32_t src = p[0], dst = p[5];
                const Rect r{p[1], p[2], p[3], p[4]}, d{p[6], p[7], p[3], p[4]};
                if (!surfaceOk(src) || !surfaceOk(dst)) return fail(kErrInvalid, std::format("{} : surface inexistante", name));
                if (!rectOk(src, r) || !rectOk(dst, d)) return fail(kErrInvalid, std::format("{} : rectangle hors de la surface", name));
                const bool overlap = src == dst && r.x < d.x + d.w && d.x < r.x + r.w && r.y < d.y + d.h && d.y < r.y + r.h;
                if (overlap) return fail(kErrInvalid, std::format("{} : source et destination se chevauchent dans la surface {}", name, src));
                onBackends([&](Backend& b) { b.copy(src, r, dst, d.x, d.y); });
                surfaces_[dst].smooth = surfaces_[dst].smooth || surfaces_[src].smooth;
                surfaces_[dst].floats = surfaces_[dst].floats || surfaces_[src].floats;
                break;
            }
            case op::Upload:
            case op::Download: {
                if (!expect(8)) return fail(kErrInvalid, std::format("{} : 8 mots attendus, {} recus", name, n));
                const Rect r{p[1], p[2], p[3], p[4]};
                const uint64_t base = address(p[5], p[6]);
                const uint64_t stride = p[7];
                if (!surfaceOk(p[0])) return fail(kErrInvalid, std::format("{} : surface {} inexistante", name, p[0]));
                if (!rectOk(p[0], r)) return fail(kErrInvalid, std::format("{} : rectangle hors de la surface {}", name, p[0]));
                if (stride < uint64_t{r.w} * 4) return fail(kErrInvalid, std::format("{} : pas de ligne {} < {} octets", name, stride, r.w * 4));
                std::vector<uint8_t> pixels(std::size_t{r.w} * r.h * 4);
                const std::size_t row = std::size_t{r.w} * 4;
                if (opcode == op::Upload) {
                    for (uint32_t y = 0; y < r.h; ++y) {
                        if (!guest.read(base + y * stride, std::span<uint8_t>(pixels.data() + y * row, row))) {
                            return fail(kErrFault, std::format("{} : pixels illisibles a 0x{:X}", name, base + y * stride));
                        }
                    }
                    onBackends([&](Backend& b) { b.upload(p[0], r, pixels); });
                    report_.uploadedBytes += pixels.size();
                    if (r.w == surfaces_[p[0]].width && r.h == surfaces_[p[0]].height) {  // whole surface replaced
                        surfaces_[p[0]].smooth = false;
                        surfaces_[p[0]].floats = false;
                    }
                } else {
                    // The guest receives the reference image (or Vulkan's when it is alone);
                    // in compare mode Vulkan's is read back too and checked at the next comparison.
                    std::vector<uint8_t> other(pixels.size());
                    bool first = true;
                    onBackends([&](Backend& b) {
                        b.download(p[0], r, first ? std::span<uint8_t>(pixels) : std::span<uint8_t>(other));
                        first = false;
                    });
                    for (uint32_t y = 0; y < r.h; ++y) {
                        if (!guest.write(base + y * stride, std::span<const uint8_t>(pixels.data() + y * row, row))) {
                            return fail(kErrFault, std::format("{} : ecriture impossible a 0x{:X}", name, base + y * stride));
                        }
                    }
                    report_.downloadedBytes += pixels.size();
                }
                break;
            }
            case op::Draw: {
                if (!expect(5)) return fail(kErrInvalid, std::format("{} : 5 mots attendus, {} recus", name, n));
                const uint32_t id = p[0], shading = p[1], count = p[2];
                if (!surfaceOk(id)) return fail(kErrInvalid, std::format("{} : surface {} inexistante", name, id));
                if (shading > 1) return fail(kErrInvalid, std::format("{} : mode de couleur {} inconnu (0 uniforme, 1 interpole)", name, shading));
                if (count == 0 || count % 3 != 0 || count > kMaxDrawVertices) {
                    return fail(kErrInvalid, std::format("{} : {} sommets (multiple de 3, de 3 a {})", name, count, kMaxDrawVertices));
                }
                std::vector<Vertex> v(count);
                if (!guest.read(address(p[3], p[4]), std::span<uint8_t>(reinterpret_cast<uint8_t*>(v.data()), v.size() * sizeof(Vertex)))) {
                    return fail(kErrFault, std::format("{} : sommets illisibles a 0x{:X}", name, address(p[3], p[4])));
                }
                for (std::size_t i = 0; i < v.size(); ++i) {
                    if (v[i].x < -kCoordinateLimit || v[i].x >= kCoordinateLimit || v[i].y < -kCoordinateLimit ||
                        v[i].y >= kCoordinateLimit) {
                        return fail(kErrInvalid, std::format("{} : sommet {} ({}/16, {}/16) hors de [-2048, 2048) pixels", name, i,
                                                             v[i].x, v[i].y));
                    }
                }
                const Shading s = shading == 1 ? Shading::Smooth : Shading::Flat;
                onBackends([&](Backend& b) { b.draw(id, v, s); });
                surfaces_[id].smooth = surfaces_[id].smooth || s == Shading::Smooth;
                report_.triangles += count / 3;
                break;
            }
            case op::LoadProgram: {
                if (n < 1) return fail(kErrInvalid, std::format("{} : numero de programme manquant", name));
                const uint32_t id = p[0];
                if (id >= kMaxPrograms) return fail(kErrInvalid, std::format("{} : programme {} hors limites (0 a {})", name, id, kMaxPrograms - 1));
                ShaderProgram program;
                if (std::string why = buildShaderProgram(std::span<const uint32_t>(p + 1, n - 1), program); !why.empty()) {
                    return fail(kErrInvalid, std::format("{} {} refuse : {}", name, id, why));
                }
                onBackends([&](Backend& b) { b.loadProgram(id, program); });
                programs_[id] = std::move(program);
                programLoaded_[id] = true;
                programRdna_[id] = false;
                ++report_.programsLoaded;
                break;
            }
            case op::LoadRdna: {
                if (n < 3) return fail(kErrInvalid, std::format("{} : numero, options et au moins un mot de code attendus", name));
                const uint32_t id = p[0], flags = p[1];
                if (id >= kMaxPrograms) return fail(kErrInvalid, std::format("{} : programme {} hors limites (0 a {})", name, id, kMaxPrograms - 1));
                if (flags & ~0xFF01U) return fail(kErrInvalid, std::format("{} : options 0x{:X} inconnues", name, flags));
                RdnaProgram program;
                if (std::string why = buildRdnaProgram(std::span<const uint32_t>(p + 2, n - 2), flags, program); !why.empty()) {
                    return fail(kErrInvalid, std::format("{} {} refuse : {}", name, id, why));
                }
                onBackends([&](Backend& b) { b.loadRdnaProgram(id, program); });
                report_.rdnaInstructions += program.code.size();
                rdnaPrograms_[id] = std::move(program);
                programLoaded_[id] = true;
                programRdna_[id] = true;
                ++report_.programsLoaded;
                ++report_.rdnaProgramsLoaded;
                break;
            }
            case op::LoadRdnaCs: {  // compute shader (v0.11)
                if (n < 3) return fail(kErrInvalid, std::format("{} : numero, options et au moins un mot de code attendus", name));
                const uint32_t id = p[0], flags = p[1];
                if (id >= kMaxPrograms) return fail(kErrInvalid, std::format("{} : programme {} hors limites (0 a {})", name, id, kMaxPrograms - 1));
                if (flags & ~0xFFFF00U) return fail(kErrInvalid, std::format("{} : options 0x{:X} inconnues", name, flags));
                RdnaProgram program;
                if (std::string why = buildRdnaProgram(std::span<const uint32_t>(p + 2, n - 2), flags | kRdnaCompute, program);
                    !why.empty()) {
                    return fail(kErrInvalid, std::format("{} {} refuse : {}", name, id, why));
                }
                onBackends([&](Backend& b) { b.loadRdnaProgram(id, program); });
                report_.rdnaInstructions += program.code.size();
                rdnaPrograms_[id] = std::move(program);
                programLoaded_[id] = true;
                programRdna_[id] = true;
                ++report_.programsLoaded;
                ++report_.rdnaProgramsLoaded;
                ++report_.rdnaComputeLoaded;
                break;
            }
            case op::LoadRdnaVs:
            case op::LoadRdnaPs: {  // graphics pipeline (v0.12)
                if (n < 3) return fail(kErrInvalid, std::format("{} : numero, options et au moins un mot de code attendus", name));
                const uint32_t id = p[0], flags = p[1];
                const bool vertex = opcode == op::LoadRdnaVs;
                if (id >= kMaxPrograms) return fail(kErrInvalid, std::format("{} : programme {} hors limites (0 a {})", name, id, kMaxPrograms - 1));
                if (flags & (vertex ? ~0xFF00U : ~0xFFFFFF00U)) return fail(kErrInvalid, std::format("{} : options 0x{:X} inconnues", name, flags));
                RdnaProgram program;
                if (std::string why = buildRdnaProgram(std::span<const uint32_t>(p + 2, n - 2), flags | (vertex ? kRdnaVertex : kRdnaPixelExport), program);
                    !why.empty()) {
                    return fail(kErrInvalid, std::format("{} {} refuse : {}", name, id, why));
                }
                onBackends([&](Backend& b) { b.loadRdnaProgram(id, program); });
                report_.rdnaInstructions += program.code.size();
                rdnaPrograms_[id] = std::move(program);
                programLoaded_[id] = true;
                programRdna_[id] = true;
                ++report_.programsLoaded;
                ++report_.rdnaProgramsLoaded;
                ++report_.rdnaGraphicsLoaded;
                break;
            }
            case op::DrawRdna:
            case op::DrawRdna3d:
            case op::DrawRdnaMrt: {
                const bool mrt = opcode == op::DrawRdnaMrt;                 // v0.14: colour targets 0..7
                const bool full = opcode == op::DrawRdna3d || mrt;          // v0.13: indices, depth, state
                const uint32_t words = mrt ? 31 : full ? 24 : 20;
                if (!expect(words)) return fail(kErrInvalid, std::format("{} : {} mots attendus, {} recus", name, words, n));
                RdnaDraw d;
                const uint32_t* q = p;
                if (mrt) {
                    for (unsigned k = 0; k < kRdnaMaxTargets; ++k) d.targets[k] = *q++;
                } else {
                    d.surface = *q++;
                }
                uint32_t state = 0;
                if (full) d.depth = *q++;
                d.vertexProgram = *q++;
                d.pixelProgram = *q++;
                d.count = *q++;
                if (full) {
                    d.indices = *q++;
                    d.indexOffset = *q++;
                    state = *q++;
                }
                for (unsigned k = 0; k < 4; ++k) d.buffers[k] = q[k];
                for (unsigned k = 0; k < 4; ++k) {
                    // v0.15: bits 12..8 = sampler of the slot (bilinear, addressing of u and v); v0.16: bit 13 linear
                    // between levels, bits 17..14 = levels - 1 (stacked in the surface); bits 31..18 zero.
                    const uint32_t word = q[4 + k];
                    if (word == kNoTexture) {
                        d.textures[k] = kNoTexture;
                        continue;
                    }
                    d.textures[k] = word & 0xFF;
                    d.samplers[k] = (word >> 8) & ((1U << kSamplerBits) - 1);
                    if (word >> (8 + kSamplerBits)) {
                        return fail(kErrInvalid, std::format("{} : texture {} : bits 31 a 18 non nuls (0x{:08X})", name, k, word));
                    }
                    for (const uint32_t mode : {samplerAddressU(d.samplers[k]), samplerAddressV(d.samplers[k])}) {
                        if (mode > kAddressMirroredRepeat) {
                            return fail(kErrInvalid, std::format("{} : texture {} : adressage {} inconnu (0 repetition, 1 bord, 2 miroir)",
                                                                 name, k, mode));
                        }
                    }
                }
                for (unsigned k = 0; k < 8; ++k) d.constants[k] = q[8 + k];
                d.index32 = (state & kDraw3dIndex32) != 0;
                d.depthTest = (state & kDraw3dDepthTest) != 0;
                d.depthWrite = (state & kDraw3dDepthWrite) != 0;
                d.depthCompare = static_cast<uint8_t>((state & kDraw3dCompareMask) >> kDraw3dCompareShift);
                d.blend = (state & kDraw3dBlend) != 0;
                d.cullFront = (state & kDraw3dCullFront) != 0;
                d.cullBack = (state & kDraw3dCullBack) != 0;
                d.frontClockwise = (state & kDraw3dFrontClockwise) != 0;
                if (mrt) {
                    // Bound targets: existing, distinct, all of the first one's size; `surface` = the first one.
                    bool first = true;
                    for (unsigned k = 0; k < kRdnaMaxTargets; ++k) {
                        const uint32_t t = d.targets[k];
                        if (t == kNoBuffer) continue;
                        if (!surfaceOk(t)) return fail(kErrInvalid, std::format("{} : cible {} : surface {} inexistante", name, k, t));
                        for (unsigned j = 0; j < k; ++j) {
                            if (d.targets[j] == t) return fail(kErrInvalid, std::format("{} : la surface {} serait les cibles {} et {}", name, t, j, k));
                        }
                        if (first) {
                            d.surface = t;
                            first = false;
                        } else if (surfaces_[t].width != surfaces_[d.surface].width || surfaces_[t].height != surfaces_[d.surface].height) {
                            return fail(kErrInvalid, std::format("{} : cible {} de {}x{}, la premiere cible fait {}x{}", name, k, surfaces_[t].width,
                                                                 surfaces_[t].height, surfaces_[d.surface].width, surfaces_[d.surface].height));
                        }
                    }
                    if (first) return fail(kErrInvalid, std::format("{} : aucune cible de couleur", name));
                } else if (!surfaceOk(d.surface)) {
                    return fail(kErrInvalid, std::format("{} : surface {} inexistante", name, d.surface));
                }
                const uint32_t targetMask = d.targetMask();
                auto isTarget = [&](uint32_t id) {
                    for (unsigned k = 0; k < kRdnaMaxTargets; ++k) {
                        if (d.target(k) == id) return true;
                    }
                    return false;
                };
                if (state & ~kDraw3dKnownBits) return fail(kErrInvalid, std::format("{} : etat 0x{:X} inconnu", name, state));
                if (d.depth != kNoBuffer) {
                    if (!surfaceOk(d.depth)) return fail(kErrInvalid, std::format("{} : profondeur : surface {} inexistante", name, d.depth));
                    if (isTarget(d.depth)) return fail(kErrInvalid, std::format("{} : la surface {} serait couleur et profondeur a la fois", name, d.depth));
                    if (surfaces_[d.depth].width != surfaces_[d.surface].width || surfaces_[d.depth].height != surfaces_[d.surface].height) {
                        return fail(kErrInvalid, std::format("{} : profondeur {}x{} pour une cible {}x{}", name, surfaces_[d.depth].width,
                                                             surfaces_[d.depth].height, surfaces_[d.surface].width, surfaces_[d.surface].height));
                    }
                    if (!d.depthTest) return fail(kErrInvalid, std::format("{} : surface de profondeur sans test de profondeur", name));
                } else if (d.depthTest || d.depthWrite) {
                    return fail(kErrInvalid, std::format("{} : test ou ecriture de profondeur sans surface de profondeur", name));
                }
                if (d.indices != kNoBuffer) {
                    if (!surfaceOk(d.indices)) return fail(kErrInvalid, std::format("{} : indices : surface {} inexistante", name, d.indices));
                    if (isTarget(d.indices) || d.indices == d.depth) {
                        return fail(kErrInvalid, std::format("{} : la surface {} serait lue (indices) et dessinee a la fois", name, d.indices));
                    }
                    const uint64_t size = d.index32 ? 4 : 2;
                    const uint64_t bytes = uint64_t{surfaces_[d.indices].width} * surfaces_[d.indices].height * 4;
                    if (d.indexOffset % size != 0) {
                        return fail(kErrInvalid, std::format("{} : decalage des indices {} non aligne sur {} octets", name, d.indexOffset, size));
                    }
                    if (d.indexOffset + uint64_t{d.count} * size > bytes) {
                        return fail(kErrInvalid, std::format("{} : {} indices de {} octets a partir de l'octet {} : au-dela des {} octets de la surface {}",
                                                             name, d.count, size, d.indexOffset, bytes, d.indices));
                    }
                } else if (d.index32 || d.indexOffset) {
                    return fail(kErrInvalid, std::format("{} : format ou decalage d'indices sans tampon d'indices", name));
                }
                auto stage = [&](unsigned id, bool vertex) {
                    return id < kMaxPrograms && programLoaded_[id] && programRdna_[id] &&
                           (vertex ? rdnaPrograms_[id].vertex : rdnaPrograms_[id].pixelExport);
                };
                if (!stage(d.vertexProgram, true)) {
                    return fail(kErrInvalid, std::format("{} : programme {} : aucun shader de sommets RDNA 2 charge", name, d.vertexProgram));
                }
                if (!stage(d.pixelProgram, false)) {
                    return fail(kErrInvalid, std::format("{} : programme {} : aucun shader de pixels a export charge", name, d.pixelProgram));
                }
                const RdnaProgram& vsp = rdnaPrograms_[d.vertexProgram];
                const RdnaProgram& psp = rdnaPrograms_[d.pixelProgram];
                if (psp.params > vsp.params) {
                    return fail(kErrInvalid, std::format("{} : le shader de pixels lit {} parametre(s), le shader de sommets en exporte {}",
                                                         name, psp.params, vsp.params));
                }
                // v0.14: every bound target is written by the pixel shader (an attachment without output would be
                // undefined in Vulkan); the exports to targets not bound are ignored.
                for (unsigned k = 0; k < kRdnaMaxTargets; ++k) {
                    if (((targetMask >> k) & 1) && !((psp.exportMask >> k) & 1)) {
                        return fail(kErrInvalid, std::format("{} : cible {} liee, le shader de pixels {} n'exporte pas mrt{}", name, k,
                                                             d.pixelProgram, k));
                    }
                }
                if (d.count == 0 || d.count % 3 != 0 || d.count > kMaxDrawVertices) {
                    return fail(kErrInvalid, std::format("{} : {} sommets (multiple de 3, de 3 a {})", name, d.count, kMaxDrawVertices));
                }
                bool texturesInexact = false;
                for (unsigned k = 0; k < 4; ++k) {
                    if (d.buffers[k] != kNoBuffer) {
                        if (!surfaceOk(d.buffers[k])) return fail(kErrInvalid, std::format("{} : tampon {} : surface {} inexistante", name, k, d.buffers[k]));
                        if (isTarget(d.buffers[k]) || d.buffers[k] == d.depth) {
                            return fail(kErrInvalid, std::format("{} : la surface {} serait lue (tampon {}) et dessinee a la fois", name, d.buffers[k], k));
                        }
                    }
                    if (d.textures[k] != kNoTexture) {
                        if (!surfaceOk(d.textures[k])) return fail(kErrInvalid, std::format("{} : texture {} : surface {} inexistante", name, k, d.textures[k]));
                        if (isTarget(d.textures[k]) || d.textures[k] == d.depth) {
                            return fail(kErrInvalid, std::format("{} : la surface {} serait lue (texture {}) et dessinee a la fois", name, d.textures[k], k));
                        }
                        // v0.16: the levels stacked in the surface (docs/gpu-rdna.md section 15).
                        const uint32_t levels = samplerLevels(d.samplers[k]);
                        const SurfaceState& t = surfaces_[d.textures[k]];
                        if (levels > 1) {
                            const uint32_t h0 = mipBaseHeight(t.height, levels);
                            if (h0 == 0) {
                                return fail(kErrInvalid, std::format("{} : texture {} : {} niveaux empiles ne remplissent pas exactement la surface {} "
                                                                     "({} x {}) : aucune hauteur du niveau 0 ne convient",
                                                                     name, k, levels, d.textures[k], t.width, t.height));
                            }
                            if (levels > mipMaxLevels(t.width, h0)) {
                                return fail(kErrInvalid, std::format("{} : texture {} : {} niveaux pour un niveau 0 de {} x {} (au plus {})", name, k,
                                                                     levels, t.width, h0, mipMaxLevels(t.width, h0)));
                            }
                        }
                        texturesInexact = texturesInexact || t.smooth || t.floats;
                    }
                }
                onBackends([&](Backend& b) { b.drawRdnaPipeline(d); });
                // Interpolated: compared with a measured tolerance (the GPU computes its own barycentric coordinates).
                for (unsigned k = 0; k < kRdnaMaxTargets; ++k) {
                    if ((targetMask >> k) & 1) surfaces_[d.target(k)].floats = true;
                }
                if (d.depth != kNoBuffer) surfaces_[d.depth].depth = true;  // compared in ulp of float32
                (void)texturesInexact;
                ++report_.rdnaDraws;
                report_.rdnaTriangles += d.count / 3;
                if (opcode == op::DrawRdna3d) ++report_.rdnaDraws3d;
                if (mrt) ++report_.rdnaDrawsMrt;
                if (d.cullFront || d.cullBack) ++report_.rdnaCulledDraws;
                if (d.indices != kNoBuffer) ++report_.rdnaIndexedDraws;
                break;
            }
            case op::DispatchRdna: {
                if (!expect(11)) return fail(kErrInvalid, std::format("{} : 11 mots attendus, {} recus", name, n));
                RdnaDispatch d;
                d.program = p[0];
                for (unsigned k = 0; k < 3; ++k) {
                    d.groups[k] = p[1 + k];
                    d.size[k] = p[4 + k];
                }
                for (unsigned k = 0; k < 4; ++k) d.buffers[k] = p[7 + k];
                if (d.program >= kMaxPrograms || !programLoaded_[d.program] || !programRdna_[d.program] ||
                    !rdnaPrograms_[d.program].compute) {
                    return fail(kErrInvalid, std::format("{} : programme {} : aucun shader de calcul RDNA 2 charge", name, d.program));
                }
                const RdnaProgram& prog = rdnaPrograms_[d.program];
                uint64_t threads = 1, total = 1;
                for (unsigned k = 0; k < 3; ++k) {
                    if (d.groups[k] == 0 || d.groups[k] > kMaxDispatchGroups) {
                        return fail(kErrInvalid, std::format("{} : {} groupes en {} (1 a {})", name, d.groups[k], "xyz"[k], kMaxDispatchGroups));
                    }
                    threads *= d.size[k];
                    total *= d.groups[k];
                }
                if (threads == 0 || threads > kRdnaMaxGroupThreads) {
                    return fail(kErrInvalid, std::format("{} : groupe de {} fils (1 a {})", name, threads, kRdnaMaxGroupThreads));
                }
                if (total * threads > kMaxDispatchThreads) {
                    return fail(kErrInvalid, std::format("{} : {} fils au total (au plus {})", name, total * threads, kMaxDispatchThreads));
                }
                if (prog.crossLane && threads > 32) {
                    return fail(kErrInvalid, std::format("{} : operations entre voies dans un groupe de {} fils : prises en charge "
                                                         "pour un groupe d'une seule vague (32 fils au plus)", name, threads));
                }
                for (unsigned k = 0; k < 4; ++k) {
                    if (d.buffers[k] != kNoBuffer && !surfaceOk(d.buffers[k])) {
                        return fail(kErrInvalid, std::format("{} : tampon {} : surface {} inexistante", name, k, d.buffers[k]));
                    }
                }
                onBackends([&](Backend& b) { b.dispatchRdna(d); });
                for (unsigned k = 0; k < 4; ++k) {
                    if (d.buffers[k] != kNoBuffer && prog.usesFloat) surfaces_[d.buffers[k]].floats = true;
                }
                ++report_.rdnaDispatches;
                report_.rdnaGroups += total;
                break;
            }
            case op::DrawProgram: {
                if (!expect(17)) return fail(kErrInvalid, std::format("{} : 17 mots attendus, {} recus", name, n));
                ProgramDraw d;
                d.surface = p[0];
                d.program = p[1];
                for (unsigned k = 0; k < kTextureSlots; ++k) d.textures[k] = p[2 + k];
                for (unsigned k = 0; k < 8; ++k) d.constants[k] = p[6 + k];
                const uint32_t count = p[14];
                if (!surfaceOk(d.surface)) return fail(kErrInvalid, std::format("{} : surface {} inexistante", name, d.surface));
                if (d.program >= kMaxPrograms || !programLoaded_[d.program]) {
                    return fail(kErrInvalid, std::format("{} : programme {} non charge", name, d.program));
                }
                if (programRdna_[d.program] && rdnaPrograms_[d.program].compute) {
                    return fail(kErrInvalid, std::format("{} : le programme {} est un shader de calcul (DISPATCH_RDNA)", name, d.program));
                }
                bool texturesInexact = false;
                for (unsigned k = 0; k < kTextureSlots; ++k) {
                    const uint32_t t = d.textures[k];
                    if (t == kNoTexture) continue;
                    if (!surfaceOk(t)) return fail(kErrInvalid, std::format("{} : texture {} : surface {} inexistante", name, k, t));
                    if (t == d.surface) {
                        return fail(kErrInvalid, std::format("{} : la surface {} serait lue (texture {}) et dessinee a la fois", name, t, k));
                    }
                    if (programRdna_[d.program] || (programs_[d.program].textureMask & (1U << k))) {
                        texturesInexact = texturesInexact || surfaces_[t].smooth || surfaces_[t].floats;
                    }
                }
                if (count == 0 || count % 3 != 0 || count > kMaxDrawVertices) {
                    return fail(kErrInvalid, std::format("{} : {} sommets (multiple de 3, de 3 a {})", name, count, kMaxDrawVertices));
                }
                std::vector<Vertex> v(count);
                if (!guest.read(address(p[15], p[16]), std::span<uint8_t>(reinterpret_cast<uint8_t*>(v.data()), v.size() * sizeof(Vertex)))) {
                    return fail(kErrFault, std::format("{} : sommets illisibles a 0x{:X}", name, address(p[15], p[16])));
                }
                for (std::size_t i = 0; i < v.size(); ++i) {
                    if (v[i].x < -kCoordinateLimit || v[i].x >= kCoordinateLimit || v[i].y < -kCoordinateLimit ||
                        v[i].y >= kCoordinateLimit) {
                        return fail(kErrInvalid, std::format("{} : sommet {} ({}/16, {}/16) hors de [-2048, 2048) pixels", name, i,
                                                             v[i].x, v[i].y));
                    }
                }
                onBackends([&](Backend& b) { b.drawProgram(d, v); });
                // Float results (and anything sampled from an inexact surface) are compared with a measured tolerance.
                const bool usesFloat = programRdna_[d.program] ? rdnaPrograms_[d.program].usesFloat : programs_[d.program].usesFloat;
                surfaces_[d.surface].floats = surfaces_[d.surface].floats || usesFloat || texturesInexact;
                ++report_.programDraws;
                report_.shadedTriangles += count / 3;
                break;
            }
            case op::Present: {
                if (!expect(1)) return fail(kErrInvalid, std::format("{} : 1 mot attendu, {} recus", name, n));
                if (!surfaceOk(p[0])) return fail(kErrInvalid, std::format("{} : surface {} inexistante", name, p[0]));
                present(p[0]);
                break;
            }
            default:
                return fail(kErrInvalid, std::format("opcode 0x{:02X} inconnu (format PVG : 0x00 a 0x0F)", opcode));
        }
        ++report_.packets;
        at += 1 + n;
    }
    onBackends([](Backend& b) { b.finish(); });
    return 0;
}

void CommandProcessor::present(unsigned id) {
    ++report_.frames;
    if (pacing_ > 0) {
        const auto due = lastPaced_ + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                          std::chrono::duration<double>(pacing_));
        if (report_.frames > 1) std::this_thread::sleep_until(due);
        lastPaced_ = std::chrono::steady_clock::now();
    }
    if (!presentHandler_) return;
    const auto now = std::chrono::steady_clock::now();
    if (!presentEveryFrame_ && report_.frames > 1 &&
        std::chrono::duration<double>(now - lastPresent_).count() < presentInterval_) {
        return;  // counted, not read back
    }
    lastPresent_ = now;
    PresentedFrame f{report_.frames, id, surfaces_[id].width, surfaces_[id].height, {}};
    Backend& b = reference_ ? *reference_ : static_cast<Backend&>(*vulkan_);
    f.rgba = b.image(id);
    presentHandler_(f);
}

void CommandProcessor::setPresentPacing(double seconds) {
    std::lock_guard lock(mutex_);
    pacing_ = seconds;
}

void CommandProcessor::setPresentHandler(PresentHandler handler, bool everyFrame, double minInterval) {
    std::lock_guard lock(mutex_);
    presentHandler_ = std::move(handler);
    presentEveryFrame_ = everyFrame;
    presentInterval_ = minInterval;
}

void CommandProcessor::compareAll() {
    if (!reference_ || !vulkan_) return;
    ++report_.comparisons;
    report_.surfaces.clear();
    GpuReport::ComparisonStep step;
    for (unsigned id = 0; id < kMaxSurfaces; ++id) {
        const SurfaceState& s = surfaces_[id];
        if (!s.exists) continue;
        const std::vector<uint8_t> a = reference_->image(id), b = vulkan_->image(id);
        SurfaceComparison c{id, s.width, s.height, 0, 0, s.smooth, s.floats};
        c.depth = s.depth;
        if (s.depth) {  // depth surface (v0.13): float32 per pixel, distance in ulp
            for (std::size_t i = 0; i + 3 < a.size() && i + 3 < b.size(); i += 4) {
                uint32_t x = 0, y = 0;
                std::memcpy(&x, a.data() + i, 4);
                std::memcpy(&y, b.data() + i, 4);
                const uint64_t ulp = floatUlpDistance(x, y);
                if (ulp) {
                    ++c.differing;
                    c.maxUlp = std::max(c.maxUlp, ulp);
                    const double d = std::fabs(static_cast<double>(std::bit_cast<float>(x)) - static_cast<double>(std::bit_cast<float>(y)));
                    if (d == d) c.maxAbsolute = std::max(c.maxAbsolute, d);  // NaN left out
                }
            }
            report_.comparedPixels += uint64_t{s.width} * s.height;
            report_.depthDifferingPixels += c.differing;
            report_.depthMaxUlp = std::max(report_.depthMaxUlp, c.maxUlp);
            report_.depthMaxAbsolute = std::max(report_.depthMaxAbsolute, c.maxAbsolute);
            report_.surfaces.push_back(c);
            step.depthDiffering += c.differing;
            step.depthMaxUlp = std::max(step.depthMaxUlp, c.maxUlp);
            continue;
        }
        for (std::size_t i = 0; i + 3 < a.size() && i + 3 < b.size(); i += 4) {
            unsigned d = 0;
            for (int k = 0; k < 4; ++k) d = std::max(d, static_cast<unsigned>(std::abs(int{a[i + static_cast<std::size_t>(k)]} - int{b[i + static_cast<std::size_t>(k)]})));
            if (d) {
                ++c.differing;
                c.maxDifference = std::max(c.maxDifference, d);
            }
        }
        if (a.size() != b.size()) c.differing = uint64_t{s.width} * s.height;
        report_.comparedPixels += uint64_t{s.width} * s.height;
        report_.differingPixels += c.differing;
        if (c.exact()) report_.differingPixelsExact += c.differing;
        report_.maxDifference = std::max(report_.maxDifference, c.maxDifference);
        if (s.floats) report_.maxDifferenceFloat = std::max(report_.maxDifferenceFloat, c.maxDifference);
        report_.surfaces.push_back(c);
        step.differing += c.differing;
        step.maxDifference = std::max(step.maxDifference, c.maxDifference);
    }
    if (report_.history.size() < 4096) report_.history.push_back(step);
}

uint64_t floatUlpDistance(uint32_t a, uint32_t b) {
    // Floats mapped to integers in their order (negative values below the positive ones; -0 == +0).
    auto ordered = [](uint32_t v) {
        return (v & 0x80000000U) ? -static_cast<int64_t>(v & 0x7FFFFFFFU) : static_cast<int64_t>(v);
    };
    const int64_t d = ordered(a) - ordered(b);
    return static_cast<uint64_t>(d < 0 ? -d : d);
}

GpuReport CommandProcessor::report() {
    std::lock_guard lock(mutex_);
    if (vulkan_) {
        report_.translationSeconds = vulkan_->translationSeconds();
        report_.exactFma = vulkan_->exactFma();
        report_.vulkanStatistics = vulkan_->clippingStatistics(report_.vulkanClippingInvocations, report_.vulkanClippingPrimitives);
    }
    if (reference_) report_.clipReference = static_cast<SoftwareGpu&>(*reference_).clipStats();
    if (report_.surfaces.empty()) {
        for (unsigned id = 0; id < kMaxSurfaces; ++id) {
            if (surfaces_[id].exists) {
                report_.surfaces.push_back(
                    {id, surfaces_[id].width, surfaces_[id].height, 0, 0, surfaces_[id].smooth, surfaces_[id].floats});
            }
        }
    }
    return report_;
}

std::vector<SurfaceImages> CommandProcessor::images() {
    std::lock_guard lock(mutex_);
    std::vector<SurfaceImages> out;
    for (unsigned id = 0; id < kMaxSurfaces; ++id) {
        if (!surfaces_[id].exists) continue;
        SurfaceImages s{id, surfaces_[id].width, surfaces_[id].height, {}, {}};
        if (reference_) s.reference = reference_->image(id);
        if (vulkan_) s.vulkan = vulkan_->image(id);
        out.push_back(std::move(s));
    }
    return out;
}

}  // namespace ps5v::gpu
