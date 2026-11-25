// ps5v-cli: headless front-end of PS5 Virtual.
// Runs, assembles and inspects programs for the experimental PVX-1 machine,
// and reports host capabilities. It never runs PS5 software.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <memory>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "compatibility/FeatureRegistry.h"
#include "compatibility/FileProbe.h"
#include "core/Logger.h"
#include "emulator/cpu/Assembler.h"
#include "emulator/cpu/Disassembler.h"
#include "emulator/diagnostics/HostMetrics.h"
#include "emulator/diagnostics/MachineReport.h"
#include "emulator/system/Machine.h"
#include "graphics/VulkanProbe.h"
#include "input/Gamepad.h"
#include "ps5v/BuildInfo.h"
#include "storage/ProgramLibrary.h"

#if defined(_WIN32)
#include <windows.h>
#endif

namespace {

using namespace ps5v;

constexpr int kExitOk = 0;
constexpr int kExitUsage = 1;
constexpr int kExitLoad = 2;
constexpr int kExitFault = 3;
constexpr int kExitTimeout = 5;

void printUsage() {
    std::cout << std::format(
        "{} {} - outil en ligne de commande\n\n"
        "Usage :\n"
        "  ps5v-cli run <programme.pvxasm|.pvx> [options]   execute un programme de la machine experimentale\n"
        "      --max-cycles N   budget de cycles invites (defaut 2000000000)\n"
        "      --hz N           horloge invitee en Hz (defaut 20000000)\n"
        "      --ram MIO        RAM invitee en Mio (defaut 16)\n"
        "      --trace N        conserve les N dernieres instructions (rapport en cas de faute)\n"
        "      --quiet          n'affiche pas la sortie console de l'invite\n"
        "      --report         affiche l'etat complet de la machine a la fin\n"
        "  ps5v-cli asm <source.pvxasm> -o <sortie.pvx>      assemble un programme\n"
        "  ps5v-cli disasm <fichier.pvx|.pvxasm>             desassemble le segment executable\n"
        "  ps5v-cli probe <fichier>                          identifie un fichier (sans l'executer)\n"
        "  ps5v-cli bench [--cycles N]                       mesure la vitesse de l'interpreteur PVX-1\n"
        "  ps5v-cli sysinfo                                  informations sur l'hote (CPU, RAM, Vulkan, manettes)\n"
        "  ps5v-cli features                                 etat reel des fonctionnalites\n"
        "  ps5v-cli version\n\n"
        "Codes de sortie : 0 succes, 1 usage, 2 chargement, 3 faute CPU, 5 budget epuise,\n"
        "                  sinon le code passe par le programme a SYS_EXIT.\n",
        build::kProjectName, build::kVersion);
}

std::optional<uint64_t> parseNumber(std::string_view s) {
    try {
        std::size_t used = 0;
        const unsigned long long v = std::stoull(std::string(s), &used, 0);
        if (used != s.size()) return std::nullopt;
        return v;
    } catch (...) {
        return std::nullopt;
    }
}

struct Args {
    std::vector<std::string> positional;
    std::vector<std::pair<std::string, std::string>> options;  // --name value
    std::vector<std::string> flags;

    [[nodiscard]] bool flag(std::string_view name) const {
        for (const auto& f : flags) {
            if (f == name) return true;
        }
        return false;
    }
    [[nodiscard]] std::optional<std::string> option(std::string_view name) const {
        for (const auto& [k, v] : options) {
            if (k == name) return v;
        }
        return std::nullopt;
    }
};

Args parseArgs(int argc, char** argv, int first, const std::vector<std::string_view>& valueOptions) {
    Args a;
    for (int i = first; i < argc; ++i) {
        const std::string_view arg = argv[i];
        bool isValueOption = false;
        for (auto opt : valueOptions) {
            if (arg == opt) isValueOption = true;
        }
        if (isValueOption && i + 1 < argc) {
            a.options.emplace_back(std::string(arg), argv[++i]);
        } else if (arg.size() > 1 && arg[0] == '-') {
            a.flags.emplace_back(arg);
        } else {
            a.positional.emplace_back(arg);
        }
    }
    return a;
}

int cmdRun(const Args& args) {
    if (args.positional.size() != 1) {
        std::cerr << "run : un fichier programme est attendu\n";
        return kExitUsage;
    }
    emu::MachineConfig config;
    uint64_t maxCycles = 2'000'000'000ULL;
    if (auto v = args.option("--max-cycles")) {
        auto n = parseNumber(*v);
        if (!n) return std::cerr << "--max-cycles invalide\n", kExitUsage;
        maxCycles = *n;
    }
    if (auto v = args.option("--hz")) {
        auto n = parseNumber(*v);
        if (!n || *n == 0) return std::cerr << "--hz invalide\n", kExitUsage;
        config.cpuFrequencyHz = *n;
    }
    if (auto v = args.option("--ram")) {
        auto n = parseNumber(*v);
        if (!n || *n == 0 || *n > 1024) return std::cerr << "--ram invalide (1..1024)\n", kExitUsage;
        config.ramSize = *n * 1024 * 1024;
    }
    if (auto v = args.option("--trace")) {
        auto n = parseNumber(*v);
        if (!n || *n > 65536) return std::cerr << "--trace invalide (0..65536)\n", kExitUsage;
        config.traceDepth = static_cast<std::size_t>(*n);
    }
    const bool quiet = args.flag("--quiet");

    auto image = storage::loadProgramFile(args.positional[0]);
    if (!image) {
        std::cerr << image.error() << '\n';
        return kExitLoad;
    }
    std::unique_ptr<emu::Machine> machine;
    try {
        machine = std::make_unique<emu::Machine>(config);
    } catch (const std::exception& e) {
        std::cerr << "configuration invalide : " << e.what() << '\n';
        return kExitUsage;
    }
    if (std::string err = machine->load(image.value()); !err.empty()) {
        std::cerr << "chargement impossible : " << err << '\n';
        return kExitLoad;
    }

    const auto t0 = std::chrono::steady_clock::now();
    emu::RunResult result;
    uint64_t remaining = maxCycles;
    std::size_t printed = 0;
    // Run in chunks so the guest console output is streamed.
    do {
        const uint64_t chunk = std::min<uint64_t>(remaining, 10'000'000);
        result = machine->run(chunk);
        remaining -= std::min(remaining, result.cycles);
        if (!quiet) {
            const std::string out = machine->console().output();
            if (out.size() > printed) {
                std::cout << out.substr(printed) << std::flush;
                printed = out.size();
            }
        }
    } while (result.reason == emu::StopReason::BudgetExhausted && remaining > 0);
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

    const emu::Cpu& cpu = machine->cpu();
    std::cerr << std::format(
        "\n[ps5v] arret : {} | cycles invites {} (dont {} inactifs) | instructions {} | temps hote {:.3f} s | "
        "{:.2f} MIPS\n",
        emu::toString(result.reason == emu::StopReason::BudgetExhausted ? emu::StopReason::BudgetExhausted
                                                                         : result.reason),
        cpu.cycles(), cpu.idleCycles(), cpu.instructionsRetired(), seconds,
        seconds > 0 ? static_cast<double>(cpu.instructionsRetired()) / seconds / 1e6 : 0.0);

    if (args.flag("--report") || result.reason == emu::StopReason::Faulted) {
        std::cerr << diag::describeMachine(*machine);
    }
    switch (result.reason) {
        case emu::StopReason::Exited: return static_cast<int>(cpu.exitCode() & 0xFF);
        case emu::StopReason::Faulted: return kExitFault;
        case emu::StopReason::Halted: return kExitOk;
        default: return kExitTimeout;
    }
}

int cmdAsm(const Args& args) {
    const auto out = args.option("-o");
    if (args.positional.size() != 1 || !out) {
        std::cerr << "asm : usage ps5v-cli asm <source.pvxasm> -o <sortie.pvx>\n";
        return kExitUsage;
    }
    std::ifstream in(args.positional[0], std::ios::binary);
    if (!in) return std::cerr << "impossible d'ouvrir " << args.positional[0] << '\n', kExitLoad;
    const std::string source((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const auto result = emu::pvx::assemble(source);
    if (!result.ok()) {
        std::cerr << result.errorReport(args.positional[0]);
        return kExitLoad;
    }
    const std::vector<uint8_t> bytes = emu::serializePvx(result.image);
    std::ofstream f(*out, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!f) return std::cerr << "ecriture impossible : " << *out << '\n', kExitLoad;
    std::cout << std::format("{} -> {} ({} octets, {} segment(s), entree 0x{:X})\n", args.positional[0], *out,
                             bytes.size(), result.image.segments.size(), result.image.entryPoint);
    return kExitOk;
}

int cmdDisasm(const Args& args) {
    if (args.positional.size() != 1) return std::cerr << "disasm : un fichier est attendu\n", kExitUsage;
    auto image = storage::loadProgramFile(args.positional[0]);
    if (!image) return std::cerr << image.error() << '\n', kExitLoad;
    for (const auto& seg : image.value().segments) {
        std::cout << std::format("; segment 0x{:08X} ({} octets, {})\n", seg.address, seg.memorySize,
                                 emu::permToString(seg.permissions));
        if (!(seg.permissions & emu::perm::Execute)) continue;
        for (std::size_t off = 0; off + 4 <= seg.data.size(); off += 4) {
            const uint32_t w = uint32_t{seg.data[off]} | (uint32_t{seg.data[off + 1]} << 8) |
                               (uint32_t{seg.data[off + 2]} << 16) | (uint32_t{seg.data[off + 3]} << 24);
            const uint64_t addr = seg.address + off;
            std::cout << std::format("{}{:08X}  {:08X}  {}\n", addr == image.value().entryPoint ? "=>" : "  ", addr,
                                     w, emu::pvx::disassemble(w, addr));
        }
    }
    return kExitOk;
}

int cmdProbe(const Args& args) {
    if (args.positional.size() != 1) return std::cerr << "probe : un fichier est attendu\n", kExitUsage;
    const compat::ProbeResult r = compat::probeFile(args.positional[0]);
    std::cout << r.summary << "\n\n" << r.details << '\n';
    return r.runnable ? kExitOk : kExitLoad;
}

int cmdBench(const Args& args) {
    uint64_t cycles = 200'000'000;
    if (auto v = args.option("--cycles")) {
        auto n = parseNumber(*v);
        if (!n || *n == 0) return std::cerr << "--cycles invalide\n", kExitUsage;
        cycles = *n;
    }
    // Mixed ALU / memory / branch loop, never terminates on its own.
    const char* source = R"(
        .title "bench"
        _start: LA r1, buffer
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
    )";
    const auto asmResult = emu::pvx::assemble(source);
    if (!asmResult.ok()) return std::cerr << asmResult.errorReport("bench"), kExitLoad;
    emu::Machine machine(emu::MachineConfig{});
    if (auto err = machine.load(asmResult.image); !err.empty()) return std::cerr << err << '\n', kExitLoad;
    const auto t0 = std::chrono::steady_clock::now();
    machine.run(cycles);
    const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    const auto instr = machine.cpu().instructionsRetired();
    std::cout << std::format(
        "Interpreteur PVX-1 : {} instructions / {} cycles invites en {:.3f} s\n"
        "  => {:.1f} MIPS, {:.1f} millions de cycles invites par seconde (hote : {})\n",
        instr, machine.cycles(), s, static_cast<double>(instr) / s / 1e6, static_cast<double>(machine.cycles()) / s / 1e6,
        diag::queryHostSystemInfo().cpuBrand);
    return kExitOk;
}

int cmdSysinfo() {
    const diag::HostSystemInfo h = diag::queryHostSystemInfo();
    std::cout << std::format("Systeme       : {} ({} {})\n", h.osPrettyName, h.osName, h.osVersion);
    std::cout << std::format("Architecture  : {}\n", h.architecture);
    std::cout << std::format("Processeur    : {} [{}], {} coeurs logiques\n", h.cpuBrand, h.cpuVendor, h.logicalCores);
    std::string feats;
    for (const auto& f : h.cpuFeatures) feats += f + ' ';
    std::cout << std::format("Extensions    : {}\n", feats.empty() ? "(non detectees)" : feats);
    std::vector<std::string> missing;
    const bool zen2 = diag::hostHasZen2BaselineFeatures(h, &missing);
    std::string missingText;
    for (const auto& m : missing) missingText += m + ' ';
    std::cout << std::format("Ext. Zen 2    : {}\n", zen2 ? "toutes presentes (information, non utilisee a ce stade)"
                                                         : "manquantes : " + missingText);
    std::cout << std::format("Memoire       : {} au total, {} disponible\n", diag::formatBytes(h.totalPhysicalMemory),
                             diag::formatBytes(h.availablePhysicalMemory));

    const gfx::VulkanProbeResult vk = gfx::probeVulkan();
    std::cout << std::format("Vulkan        : {}\n",
                             vk.instanceCreated ? "instance " + vk.instanceVersion : "indisponible - " + vk.error);
    for (const auto& d : vk.devices) {
        std::cout << std::format("  - {} [{}] API {} | VRAM locale {} | timestamps {}\n", d.name, d.type,
                                 d.apiVersion, diag::formatBytes(d.deviceLocalMemory), d.supportsTimestamps ? "oui" : "non");
    }

    auto pads = input::createGamepadManager();
    std::cout << std::format("Manettes      : {} ({})\n", pads->backendName(), pads->statusMessage());
    for (const auto& p : pads->devices()) {
        std::cout << std::format("  - {} [{}] vibration={} LED={}\n", p.name, p.typeName, p.hasRumble, p.hasLed);
    }
    if (pads->available() && pads->devices().empty()) std::cout << "  (aucune manette connectee)\n";
    std::cout << std::format("Build         : {} {} ({} {}, {})\n", build::kProjectName, build::kVersion,
                             build::kCompilerId, build::kCompilerVersion, build::kBuildType);
    return kExitOk;
}

int cmdFeatures() {
    for (const auto& f : compat::features()) {
        std::cout << std::format("[{:<14}] {} / {}\n    {}\n    Verification : {}\n", compat::toString(f.status),
                                 f.area, f.name, f.description, f.validation);
    }
    return kExitOk;
}

}  // namespace

int main(int argc, char** argv) {
#if defined(_WIN32)
    SetConsoleOutputCP(CP_UTF8);
#endif
    auto console = std::make_shared<ConsoleSink>();
    Logger::instance().addSink(console);
    Logger::instance().setLevel(LogLevel::Warning);
    if (const char* lvl = std::getenv("PS5V_LOG_LEVEL")) {
        if (auto l = parseLogLevel(lvl)) Logger::instance().setLevel(*l);
    }

    if (argc < 2) {
        printUsage();
        return kExitUsage;
    }
    const std::string_view cmd = argv[1];
    const Args args = parseArgs(argc, argv, 2, {"--max-cycles", "--hz", "--ram", "--trace", "--cycles", "-o"});
    int code = kExitUsage;
    if (cmd == "run") code = cmdRun(args);
    else if (cmd == "asm") code = cmdAsm(args);
    else if (cmd == "disasm") code = cmdDisasm(args);
    else if (cmd == "probe") code = cmdProbe(args);
    else if (cmd == "bench") code = cmdBench(args);
    else if (cmd == "sysinfo") code = cmdSysinfo();
    else if (cmd == "features") code = cmdFeatures();
    else if (cmd == "version") {
        std::cout << build::kProjectName << ' ' << build::kVersion << '\n';
        code = kExitOk;
    } else {
        printUsage();
    }
    Logger::instance().flush();
    return code;
}
