#include "gpu/CommandProcessor.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <format>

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
                surfaces_[id] = {true, false, width, height};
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
                    surfaces_[p[0]].smooth = surfaces_[p[0]].smooth && !(r.w == surfaces_[p[0]].width && r.h == surfaces_[p[0]].height);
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
            default:
                return fail(kErrInvalid, std::format("opcode 0x{:02X} inconnu (format PVG : 0x00 a 0x06)", opcode));
        }
        ++report_.packets;
        at += 1 + n;
    }
    onBackends([](Backend& b) { b.finish(); });
    return 0;
}

void CommandProcessor::compareAll() {
    if (!reference_ || !vulkan_) return;
    ++report_.comparisons;
    report_.surfaces.clear();
    for (unsigned id = 0; id < kMaxSurfaces; ++id) {
        const SurfaceState& s = surfaces_[id];
        if (!s.exists) continue;
        const std::vector<uint8_t> a = reference_->image(id), b = vulkan_->image(id);
        SurfaceComparison c{id, s.width, s.height, 0, 0, s.smooth};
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
        if (!s.smooth) report_.differingPixelsExact += c.differing;
        report_.maxDifference = std::max(report_.maxDifference, c.maxDifference);
        report_.surfaces.push_back(c);
    }
}

GpuReport CommandProcessor::report() {
    std::lock_guard lock(mutex_);
    if (report_.surfaces.empty()) {
        for (unsigned id = 0; id < kMaxSurfaces; ++id) {
            if (surfaces_[id].exists) {
                report_.surfaces.push_back({id, surfaces_[id].width, surfaces_[id].height, 0, 0, surfaces_[id].smooth});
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
