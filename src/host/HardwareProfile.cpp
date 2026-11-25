#include "host/HardwareProfile.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>

#include "emulator/cpu/Assembler.h"
#include "emulator/system/Machine.h"

namespace ps5v::host {

double measureInterpreterCyclesPerSecond(double seconds) {
    // Same instruction mix as `ps5v-cli bench` (ALU, load/store, branches).
    static const char* kSource = R"PVX(
        .title "Mesure de l'interpreteur (calibration)"
        _start: LA r1, buffer
                LI r0, 0
                LI r2, 0
                LI r3, 1
        loop:   ADD r2, r2, r3
                XOR r4, r2, r3
                SHLI r5, r4, 3
                ST64 r5, [r1+0]
                LD64 r6, [r1+0]
                ADDI r3, r3, 1
                ANDI r7, r3, 255
                BNE r7, r0, loop
                LI r3, 1
                JMP loop
        .data
        buffer: .dword 0
    )PVX";
    const auto program = emu::pvx::assemble(kSource);
    if (!program.ok()) return 0.0;
    emu::Machine machine(emu::MachineConfig{});
    if (!machine.load(program.image).empty()) return 0.0;
    machine.run(200'000);  // warm-up (caches, branch predictors)
    const auto t0 = std::chrono::steady_clock::now();
    const uint64_t c0 = machine.cycles();
    double elapsed = 0.0;
    do {
        machine.run(2'000'000);
        elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    } while (elapsed < seconds);
    return static_cast<double>(machine.cycles() - c0) / elapsed;
}

std::string bestVulkanDevice(const gfx::VulkanProbeResult& probe) {
    const gfx::VulkanDeviceInfo* best = nullptr;
    for (const auto& d : probe.devices) {
        if (!best || d.rank > best->rank || (d.rank == best->rank && d.deviceLocalMemory > best->deviceLocalMemory)) {
            best = &d;
        }
    }
    return best ? best->name : std::string{};
}

HardwareRecommendation recommendConfig(const EmulatorConfig& base, const diag::HostSystemInfo& host,
                                       const CpuTopology& topo, const gfx::VulkanProbeResult& vulkan,
                                       double measured) {
    HardwareRecommendation r;
    r.config = base;
    r.measuredCyclesPerSecond = measured;
    EmulatorConfig& c = r.config;

    // --- Processor: one guest core per fast physical core, one core left to the system.
    const unsigned fast = topo.performanceCores;
    c.guestCores = std::clamp(fast > 1 ? fast - 1 : 1U, 1U, 8U);
    r.reasons.push_back(std::format(
        "Processeur : {} cœurs physiques{}{} → {} cœur(s) invité(s), chacun sur son propre thread ; un cœur reste "
        "libre pour l'interface, le rendu et le système.",
        topo.physicalCores, topo.hybrid ? std::format(" ({} performants + {} économes, ces derniers ne sont pas utilisés)",
                                                       topo.performanceCores, topo.efficiencyCores)
                                        : std::string(),
        topo.smt ? ", SMT actif" : "", c.guestCores));

    // --- Guest clock from the measured interpreter speed, with 40 % headroom.
    if (measured > 0.0) {
        const double mhz = std::clamp(std::floor(measured * 0.6 / 1e6), 10.0, 1000.0);
        c.cpuFrequencyHz = static_cast<uint64_t>(mhz) * 1'000'000;
        r.reasons.push_back(std::format(
            "Vitesse mesurée de l'interpréteur sur ce processeur : {:.0f} millions de cycles/s par cœur → horloge "
            "invitée cible {:.0f} MHz (60 % de la capacité, pour garder une marge).",
            measured / 1e6, mhz));
    }
    c.smpQuantum = 10'000;

    // --- Memory: size the guest RAM from the free memory; pages are only used when touched.
    const uint64_t availMiB = host.availablePhysicalMemory >> 20;
    c.ramSizeMiB = availMiB >= 16 * 1024 ? 1024 : availMiB >= 8 * 1024 ? 512 : availMiB >= 4 * 1024 ? 256 : 64;
    c.largePages = availMiB >= 4ULL * c.ramSizeMiB;
    c.lockGuestMemory = false;
    r.reasons.push_back(std::format(
        "Mémoire : {} disponibles → RAM invitée {} Mio (maximum de la machine expérimentale : 1 Gio ; seules les pages "
        "réellement utilisées occupent de la mémoire). Pages larges : {}.",
        diag::formatBytes(host.availablePhysicalMemory), c.ramSizeMiB,
        c.largePages ? "demandées (si le système les autorise)" : "non (mémoire libre insuffisante)"));

    // --- GPU.
    r.gpu = bestVulkanDevice(vulkan);
    const auto it = std::find_if(vulkan.devices.begin(), vulkan.devices.end(), [&](const auto& d) { return d.name == r.gpu; });
    if (it == vulkan.devices.end()) {
        c.renderBackend = RenderBackendChoice::Software;
        c.gpuDevice = "auto";
        r.reasons.push_back("GPU : aucun périphérique Vulkan utilisable → rendu logiciel.");
    } else {
        c.gpuDevice = r.gpu;
        if (it->rank > 0) {
            c.renderBackend = RenderBackendChoice::Vulkan;
            r.reasons.push_back(std::format("GPU : {} ({}, {} de mémoire dédiée){} → rendu Vulkan sur ce GPU.", it->name,
                                            it->type, diag::formatBytes(it->deviceLocalMemory),
                                            vulkan.devices.size() > 1 ? ", préféré aux autres GPU détectés" : ""));
        } else {
            c.renderBackend = RenderBackendChoice::Auto;
            r.reasons.push_back(std::format("GPU : seul un périphérique Vulkan logiciel est disponible ({}) → rendu "
                                            "automatique (Vulkan logiciel, sinon QPainter). Mettez à jour le pilote "
                                            "graphique si votre PC possède un GPU.",
                                            it->name));
        }
    }

    // --- Threads.
    c.threadPriority = "above_normal";
    c.disablePowerThrottling = true;
    c.pinThreads = false;
    r.reasons.push_back(
        "Threads d'émulation : priorité « au-dessus de la normale », mode économie d'énergie désactivé, placement "
        "indiqué au planificateur sur les cœurs performants (sans affinité stricte pour ne pas gêner les autres "
        "applications).");
    for (auto& msg : validateConfig(c)) r.reasons.push_back("Correction : " + msg);
    return r;
}

}  // namespace ps5v::host
