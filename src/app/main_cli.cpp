// ps5v-cli: headless front-end of PS5 Virtual.
// Runs, assembles and inspects programs for the experimental PVX-1 machine,
// and reports host capabilities. It never runs PS5 software.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <cstring>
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
#include "emulator/system/Abi.h"
#include "graphics/VulkanProbe.h"
#include "host/CpuTopology.h"
#include "host/HardwareProfile.h"
#include "host/HostMemory.h"
#include "host/ThreadTuning.h"
#include "input/Gamepad.h"
#include "loader/ElfLoader.h"
#include "ps5v/BuildInfo.h"
#include "storage/ProgramLibrary.h"
#include "x86/X86Disassembler.h"
#include "x86/X86Program.h"
#include "x86/NativeRunner.h"
#include "gpu/CommandProcessor.h"
#include "gpu/Png.h"
#include "x86/X86System.h"

#if defined(_WIN32)
#include <windows.h>
#endif

namespace {

using namespace ps5v;

constexpr int kExitOk = 0;
constexpr int kExitUsage = 1;
constexpr int kExitLoad = 2;
constexpr int kExitFault = 3;
constexpr int kExitUnsupported = 4;
constexpr int kExitTimeout = 5;
constexpr int kExitMismatch = 6;

void printUsage() {
    std::cout << std::format(
        "{} {} - outil en ligne de commande\n\n"
        "Usage :\n"
        "  ps5v-cli run <programme.pvxasm|.pvx> [options]   execute un programme de la machine experimentale\n"
        "      --max-cycles N   budget de cycles invites (defaut 2000000000)\n"
        "      --hz N           horloge invitee en Hz (defaut 20000000)\n"
        "      --ram MIO        RAM invitee en Mio (defaut 16)\n"
        "      --trace N        conserve les N dernieres instructions (rapport en cas de faute)\n"
        "      --cores N        coeurs invites (1..8), executes en parallele sur des threads hote\n"
        "      --sequential     coeurs executes a tour de role sur un seul thread (deterministe)\n"
        "      --quiet          n'affiche pas la sortie console de l'invite\n"
        "      --report         affiche l'etat complet de la machine a la fin\n"
        "  ps5v-cli asm <source.pvxasm> -o <sortie.pvx>      assemble un programme\n"
        "  ps5v-cli disasm <fichier.pvx|.pvxasm>             desassemble le segment executable\n"
        "  ps5v-cli probe <fichier>                          identifie un fichier (sans l'executer)\n"
        "  ps5v-cli elf <fichier.elf> [--load] [--base ADR]  analyse un ELF64 x86-64 non chiffre ; --load le\n"
        "                                                    charge en memoire invitee (pas d'execution x86-64)\n"
        "  ps5v-cli x86dis <fichier.elf> [--base ADR] [--max N]  desassemble le code x86-64 (Zydis, syntaxe Intel)\n"
        "  ps5v-cli x86run <fichier.elf> [options]           execute un programme x86-64 de test (interpreteur,\n"
        "                                                    ABI de test du projet : ce n'est pas l'ABI de la PS5)\n"
        "      --max N          budget d'instructions (defaut 10000000000)\n"
        "      --trace N        affiche les N dernieres instructions en cas d'arret anormal\n"
        "      --quiet          n'affiche pas la sortie du programme\n"
        "      --cores N        coeurs invites (1..8) : threads du programme repartis par quanta\n"
        "      --sequential     coeurs executes a tour de role sur un seul thread hote (deterministe)\n"
        "      --quantum N      instructions par coeur entre deux points d'ordonnancement (defaut 20000)\n"
        "      --lockstep       mode parallele de la v0.5 (tours synchronises par barrieres), pour comparaison\n"
        "      --profile        mesures de l'ordonnancement (tours, pauses, attentes, appels par type)\n"
        "      --no-jit         interpreteur seul (la recompilation dynamique des blocs est active par defaut\n"
        "                       quand l'hote est un x86-64)\n"
        "      --jit-threshold N  un bloc est traduit a sa N-ieme execution (defaut 2)\n"
        "      --gpu MODE       commandes graphiques (appel 16) : reference (rendu logiciel, defaut), vulkan,\n"
        "                       compare (les deux, images comparees pixel a pixel apres chaque soumission)\n"
        "      --gpu-dump DIR   enregistre les surfaces en PNG a la fin (et les ecarts en mode compare)\n"
        "      --gpu-frames DIR enregistre chaque image presentee (paquet PRESENT) : frame00001.png...\n"
        "      --jit-verify     execute deux fois en mode sequentiel (interpreteur seul, puis code traduit) et\n"
        "                       compare tout : sortie, fin, instructions par coeur et par thread, registres,\n"
        "                       empreinte de toute la memoire invitee\n"
        "      --native         execution native sur le processeur hote (SANS isolation : reservee aux\n"
        "                       programmes de test du projet ; syscall remplace par un piege)\n"
        "      --compare        interpreteur puis natif : sorties comparees et temps mesures\n"
        "      --timeout S      delai maximal de l'execution native en secondes (defaut 60)\n"
        "  ps5v-cli bench [--cycles N] [--cores N] [--quantum N]  vitesse mesuree, 1 coeur puis N coeurs en parallele\n"
        "  ps5v-cli sysinfo                                  informations sur l'hote (CPU, RAM, Vulkan, manettes)\n"
        "  ps5v-cli features                                 etat reel des fonctionnalites\n"
        "  ps5v-cli version\n\n"
        "Codes de sortie : 0 succes, 1 usage, 2 chargement, 3 faute CPU, 4 instruction non prise en charge,\n"
        "                  5 budget epuise, 6 resultats differents (--compare),\n"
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
    if (auto v = args.option("--cores")) {
        auto n = parseNumber(*v);
        if (!n || *n == 0 || *n > emu::abi::kMaxCores) return std::cerr << "--cores invalide (1..8)\n", kExitUsage;
        config.cores = static_cast<unsigned>(*n);
        config.parallel = config.cores > 1 && !args.flag("--sequential");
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
    uint64_t instructions = 0;
    for (const auto& core : machine->coreStats()) instructions += core.instructions;
    std::cerr << std::format(
        "\n[ps5v] arret : {} | cycles invites {} (dont {} inactifs, coeur 0) | instructions {} ({} coeur(s){}) | "
        "temps hote {:.3f} s | {:.2f} MIPS\n",
        emu::toString(result.reason), cpu.cycles(), cpu.idleCycles(), instructions, config.cores,
        config.parallel ? ", en parallele" : "", seconds,
        seconds > 0 ? static_cast<double>(instructions) / seconds / 1e6 : 0.0);
    if (result.reason == emu::StopReason::Faulted && machine->stopCore() != 0) {
        std::cerr << std::format("[ps5v] faute sur le coeur {} : {}\n", machine->stopCore(),
                                 machine->cpu(machine->stopCore()).fault().description);
    }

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

std::optional<uint64_t> baseOption(const Args& args, const loader::ElfImage& image) {
    if (auto v = args.option("--base")) return parseNumber(*v);
    return image.positionIndependent() ? loader::kDefaultPieBase : 0;
}

int cmdElf(const Args& args) {
    if (args.positional.size() != 1) return std::cerr << "elf : un fichier est attendu\n", kExitUsage;
    auto parsed = loader::readElfFile(args.positional[0]);
    if (!parsed) return std::cerr << "elf : " << parsed.error() << '\n', kExitLoad;
    const loader::ElfImage& img = parsed.value();
    std::cout << std::format("Fichier     : {}\nType        : {} ({})\nMachine     : x86-64\nPoint d'entree : 0x{:x}\n"
                             "Etendue     : 0x{:x} - 0x{:x}\nRelocations : {}\n",
                             args.positional[0], loader::elfTypeName(img.type),
                             img.positionIndependent() ? "position independante" : "adresses fixes", img.entry,
                             img.lowestAddress, img.highestAddress, img.relocations.size());
    std::cout << "\nSegments :\n  Type           Offset     Adresse virt.       Fichier    Memoire    Droits\n";
    for (const auto& seg : img.segments) {
        std::cout << std::format("  {:<14} 0x{:08x} 0x{:016x} 0x{:08x} 0x{:08x} {}\n", loader::segmentTypeName(seg.type),
                                 seg.offset, seg.vaddr, seg.fileSize, seg.memSize, loader::segmentFlagsToString(seg.flags));
    }
    if (!img.sections.empty()) {
        std::cout << "\nSections (informatif) :\n";
        for (const auto& sec : img.sections) {
            if (sec.name.empty()) continue;
            std::cout << std::format("  {:<20} 0x{:016x} {:>8} octets{}\n", sec.name, sec.addr, sec.size,
                                     (sec.flags & 0x4) ? "  [code]" : "");
        }
    }
    if (!img.relocations.empty()) {
        std::cout << "\nRelocations :\n";
        for (const auto& r : img.relocations) {
            std::cout << std::format("  0x{:016x} {} {:+#x}\n", r.offset, loader::relocationTypeName(r.type), r.addend);
        }
    }
    for (const auto& note : img.notes) std::cout << "Remarque : " << note << '\n';

    if (args.flag("--load")) {
        const auto base = baseOption(args, img);
        if (!base) return std::cerr << "elf : --base invalide\n", kExitUsage;
        emu::GuestMemory memory;
        auto loaded = loader::mapIntoMemory(img, memory, *base);
        if (!loaded) return std::cerr << "elf : chargement refuse : " << loaded.error() << '\n', kExitLoad;
        std::cout << std::format("\nCharge en memoire invitee (base 0x{:x}) :\n", loaded.value().base);
        for (const auto& m : loaded.value().mappings) {
            std::cout << std::format("  0x{:016x} - 0x{:016x}  {}\n", m.address, m.address + m.size,
                                     emu::permToString(m.permissions));
        }
        std::cout << std::format("  entree 0x{:x}, {} relocation(s) appliquee(s), {} page(s) RELRO en lecture seule\n",
                                 loaded.value().entry, loaded.value().relocationsApplied, loaded.value().relroPages);
        std::cout << "Execution : non disponible (aucun CPU x86-64 n'est encore emule ; voir docs/roadmap.md).\n";
    }
    return kExitOk;
}

int cmdX86Dis(const Args& args) {
    if (args.positional.size() != 1) return std::cerr << "x86dis : un fichier est attendu\n", kExitUsage;
    auto parsed = loader::readElfFile(args.positional[0]);
    if (!parsed) return std::cerr << "x86dis : " << parsed.error() << '\n', kExitLoad;
    const loader::ElfImage& img = parsed.value();
    // Default: the file's own addresses, like llvm-objdump (comparable listings).
    uint64_t base = 0;
    if (auto v = args.option("--base")) {
        auto n = parseNumber(*v);
        if (!n) return std::cerr << "x86dis : --base invalide\n", kExitUsage;
        base = *n;
    }
    std::size_t limit = SIZE_MAX;
    if (auto v = args.option("--max")) {
        auto n = parseNumber(*v);
        if (!n || *n == 0) return std::cerr << "x86dis : --max invalide\n", kExitUsage;
        limit = static_cast<std::size_t>(*n);
    }
    std::cout << std::format("; {} - decodeur {}, syntaxe Intel\n", args.positional[0], x86::decoderVersion());
    std::size_t shown = 0, invalid = 0;
    for (const auto& range : x86::disassembleExecutable(img, base)) {
        std::cout << std::format("\n; {} @ 0x{:x}\n", range.name, range.start);
        for (const auto& ins : range.instructions) {
            if (shown++ == limit) return kExitOk;
            if (!ins.valid) ++invalid;
            std::cout << std::format("{}{:>16x}: {:<30} {}\n", ins.address == base + img.entry ? "=>" : "  ",
                                     ins.address, x86::bytesToHex(ins), ins.text);
        }
    }
    std::cout << std::format("\n; {} instruction(s), {} octet(s) non decodable(s)\n", shown, invalid);
    return kExitOk;
}

int cmdX86Run(const Args& args) {
    if (args.positional.size() != 1) return std::cerr << "x86run : un fichier est attendu\n", kExitUsage;
    auto parsed = loader::readElfFile(args.positional[0]);
    if (!parsed) return std::cerr << "x86run : " << parsed.error() << '\n', kExitLoad;
    x86::ProgramRunOptions options;
    if (auto v = args.option("--max")) {
        auto n = parseNumber(*v);
        if (!n || *n == 0) return std::cerr << "x86run : --max invalide\n", kExitUsage;
        options.maxInstructions = *n;
    }
    if (auto v = args.option("--trace")) {
        auto n = parseNumber(*v);
        if (!n || *n > 4096) return std::cerr << "x86run : --trace invalide (0..4096)\n", kExitUsage;
        options.traceDepth = static_cast<std::size_t>(*n);
    }
    const bool quiet = args.flag("--quiet");
    auto stopCode = [](const x86::StopInfo& st) {
        switch (st.reason) {
            case x86::StopReason::Exited: return static_cast<int>(st.exitCode & 0xFF);
            case x86::StopReason::InstructionLimit: return kExitTimeout;
            case x86::StopReason::Unsupported: return kExitUnsupported;
            default: return kExitFault;
        }
    };
    x86::NativeRunOptions nativeOptions;
    if (auto v = args.option("--timeout")) {
        try {
            nativeOptions.timeoutSeconds = std::stod(*v);
        } catch (...) {
            nativeOptions.timeoutSeconds = 0;
        }
        if (!(nativeOptions.timeoutSeconds > 0)) return std::cerr << "x86run : --timeout invalide\n", kExitUsage;
    }
    if (args.flag("--native")) {
        auto nat = x86::runNative(parsed.value(), nativeOptions);
        if (!nat) return std::cerr << "x86run : " << nat.error() << '\n', kExitLoad;
        const x86::NativeRunResult& r = nat.value();
        if (!quiet) std::cout << r.output << std::flush;
        const std::string_view state =
            r.stop.reason == x86::StopReason::InstructionLimit ? "delai depasse" : x86::toString(r.stop.reason);
        std::cerr << std::format("[natif] {} : {:.4f} s, {} appels systeme ({} sites syscall remplaces), base 0x{:X}\n",
                                 state, r.seconds, r.syscalls, r.patchedSyscalls, r.base);
        if (r.stop.reason == x86::StopReason::Exited) {
            std::cerr << std::format("[natif] code de sortie : {}\n", r.stop.exitCode);
        } else {
            std::cerr << "[natif] " << r.stop.message << '\n';
        }
        return stopCode(r.stop);
    }
    if (args.flag("--compare")) {
        auto interp = x86::runProgram(parsed.value(), options);
        if (!interp) return std::cerr << "x86run : chargement refuse : " << interp.error() << '\n', kExitLoad;
        auto nat = x86::runNative(parsed.value(), nativeOptions);
        if (!nat) return std::cerr << "x86run : " << nat.error() << '\n', kExitLoad;
        const auto& a = interp.value();
        const auto& b = nat.value();
        if (!quiet) std::cout << a.output << std::flush;
        auto describe = [](const x86::StopInfo& st) {
            return st.reason == x86::StopReason::Exited ? std::format("code {}", st.exitCode) : st.message;
        };
        const bool same = a.output == b.output && a.stop.reason == b.stop.reason && a.stop.exitCode == b.stop.exitCode;
        std::cout << std::format("\n                 {:>14} {:>14}\n", "interpreteur", "natif");
        std::cout << std::format("  fin            {:>14} {:>14}\n", describe(a.stop), describe(b.stop));
        std::cout << std::format("  sortie         {:>14} {:>14}\n", std::format("{} octets", a.output.size()),
                                 std::format("{} octets", b.output.size()));
        std::cout << std::format("  temps          {:>12.4f} s {:>12.4f} s\n", a.seconds, b.seconds);
        std::cout << std::format("  instructions   {:>14}\n", a.instructions);
        if (a.seconds > 0 && b.seconds > 0) {
            std::cout << std::format("  vitesse        {:>9.1f} MIPS {:>9.1f} MIPS (estimation : meme nombre d'instructions)\n",
                                     static_cast<double>(a.instructions) / a.seconds / 1e6,
                                     static_cast<double>(a.instructions) / b.seconds / 1e6);
            std::cout << std::format("  rapport        l'interpreteur est {:.1f} fois plus lent que l'execution native\n",
                                     a.seconds / b.seconds);
        }
        std::cout << (same ? "  resultat       IDENTIQUES (sortie et fin du programme)\n"
                           : "  resultat       DIFFERENTS\n");
        return same ? kExitOk : kExitMismatch;
    }
    // Interpreter: the x86-64 system layer (threads, memory, TLS) on N guest cores.
    x86::SystemConfig sys;
    sys.maxInstructions = options.maxInstructions;
    sys.traceDepth = options.traceDepth;
    if (auto v = args.option("--cores")) {
        auto n = parseNumber(*v);
        if (!n || *n < 1 || *n > 8) return std::cerr << "x86run : --cores invalide (1..8)\n", kExitUsage;
        sys.cores = static_cast<unsigned>(*n);
    }
    if (auto v = args.option("--quantum")) {
        auto n = parseNumber(*v);
        if (!n || *n < 100) return std::cerr << "x86run : --quantum invalide (100 au minimum)\n", kExitUsage;
        sys.quantum = *n;
    }
    sys.parallel = !args.flag("--sequential");
    sys.lockstep = args.flag("--lockstep");
    sys.jit.enabled = !args.flag("--no-jit");
    if (auto v = args.option("--jit-threshold")) {
        auto n = parseNumber(*v);
        if (!n || *n < 1 || *n > 1000000) return std::cerr << "x86run : --jit-threshold invalide (1..1000000)\n", kExitUsage;
        sys.jit.threshold = static_cast<unsigned>(*n);
    }
    if (sys.jit.enabled && !x86::jit::unavailableReason().empty()) {
        std::cerr << "x86run : recompilation dynamique indisponible : " << x86::jit::unavailableReason()
                  << " (interpreteur seul)\n";
    }
    const host::EmulationThreadPolicy policy;
    sys.workerThreadSetup = [policy](unsigned core) { return host::tuneEmulationThread(core, policy); };
    if (sys.parallel && sys.cores > 1) host::tuneEmulationThread(0, policy);
    if (!quiet) {
        sys.onOutput = [](std::string_view text) { std::cout << text << std::flush; };
    }
    if (args.flag("--jit-verify")) {
        if (const std::string why = x86::jit::unavailableReason(); !why.empty()) {
            return std::cerr << "x86run : --jit-verify indisponible : " << why << '\n', kExitUsage;
        }
        x86::SystemConfig v = sys;
        v.parallel = false;  // deterministic: both runs must agree to the instruction
        v.hashMemory = true;
        v.onOutput = {};
        v.jit.enabled = false;
        auto gpuA = gpu::CommandProcessor::create(gpu::Mode::Reference).value();  // graphics commands: one per run
        v.gpu = gpuA.get();
        auto ra = x86::runSystem(parsed.value(), v);
        v.jit.enabled = true;
        auto gpuB = gpu::CommandProcessor::create(gpu::Mode::Reference).value();
        v.gpu = gpuB.get();
        auto rb = x86::runSystem(parsed.value(), v);
        if (!ra || !rb) return std::cerr << "x86run : chargement refuse\n", kExitLoad;
        const x86::SystemRunResult& a = ra.value();
        const x86::SystemRunResult& b = rb.value();
        if (!quiet) std::cout << a.output << std::flush;
        std::vector<std::string> diffs;
        auto check = [&diffs](bool same, std::string what) {
            if (!same) diffs.push_back(std::move(what));
        };
        check(a.stop.reason == b.stop.reason && a.stop.exitCode == b.stop.exitCode && a.stop.address == b.stop.address &&
                  a.stop.message == b.stop.message,
              "fin du programme");
        check(a.output == b.output, "sortie");
        check(a.instructions == b.instructions && a.coreInstructions == b.coreInstructions, "instructions executees");
        check(a.syscalls == b.syscalls && a.rounds == b.rounds, "appels systeme / quanta");
        bool threadsSame = a.threads.size() == b.threads.size();
        for (std::size_t i = 0; threadsSame && i < a.threads.size(); ++i) {
            threadsSame = a.threads[i].instructions == b.threads[i].instructions && a.threads[i].state == b.threads[i].state &&
                          a.threads[i].exitCode == b.threads[i].exitCode;
        }
        check(threadsSame, "threads (instructions, etat, code de sortie)");
        bool regsSame = a.finalState.gpr == b.finalState.gpr && a.finalState.rip == b.finalState.rip &&
                        ((a.finalState.rflags ^ b.finalState.rflags) & x86::flags::Status) == 0 &&
                        a.finalState.fsBase == b.finalState.fsBase && a.finalState.mxcsr == b.finalState.mxcsr;
        for (std::size_t i = 0; i < 16; ++i) regsSame = regsSame && a.finalState.ymm[i].bytes == b.finalState.ymm[i].bytes;
        check(regsSame, "registres finaux");
        check(a.memoryHash == b.memoryHash, "memoire invitee");
        auto describe = [](const x86::StopInfo& st) {
            return st.reason == x86::StopReason::Exited ? std::format("code {}", st.exitCode) : std::string(x86::toString(st.reason));
        };
        std::cout << std::format("\n                 {:>18} {:>18}\n", "interpreteur", "code traduit");
        std::cout << std::format("  fin            {:>18} {:>18}\n", describe(a.stop), describe(b.stop));
        std::cout << std::format("  instructions   {:>18} {:>18}\n", a.instructions, b.instructions);
        std::cout << std::format("  temps          {:>16.4f} s {:>16.4f} s\n", a.seconds, b.seconds);
        std::cout << std::format("  memoire        {:>18x} {:>18x}\n", a.memoryHash, b.memoryHash);
        std::cout << std::format("  traduit        {:>18} {:>17.1f} %\n", "-",
                                 b.instructions ? 100.0 * static_cast<double>(b.jit.executed) / static_cast<double>(b.instructions) : 0.0);
        if (diffs.empty()) {
            std::cout << "  resultat       IDENTIQUES (sortie, fin, instructions, threads, registres, memoire)\n";
            return kExitOk;
        }
        std::string list;
        for (const auto& d : diffs) list += (list.empty() ? "" : ", ") + d;
        std::cout << "  resultat       DIFFERENTS : " << list << '\n';
        return kExitMismatch;
    }
    // Graphics commands: CPU reference by default, Vulkan or both on request.
    std::unique_ptr<gpu::CommandProcessor> gpuProcessor;
    {
        const std::string mode = args.option("--gpu").value_or("reference");
        gpu::Mode m = gpu::Mode::Reference;
        if (mode == "vulkan") {
            m = gpu::Mode::Vulkan;
        } else if (mode == "compare") {
            m = gpu::Mode::Compare;
        } else if (mode != "reference") {
            return std::cerr << "x86run : --gpu invalide (reference, vulkan ou compare)\n", kExitUsage;
        }
        auto created = gpu::CommandProcessor::create(m);
        if (!created) return std::cerr << "x86run : " << created.error() << '\n', kExitLoad;
        gpuProcessor = std::move(created).value();
        sys.gpu = gpuProcessor.get();
        if (auto dir = args.option("--gpu-frames")) {
            std::error_code ec;
            std::filesystem::create_directories(*dir, ec);
            const std::filesystem::path folder(*dir);
            gpuProcessor->setPresentHandler(
                [folder](const gpu::PresentedFrame& f) {
                    const auto path = folder / std::format("frame{:05}.png", f.number);
                    if (const std::string err = gpu::writePng(path, f.width, f.height, f.rgba); !err.empty()) {
                        std::cerr << "[gpu] " << err << '\n';
                    }
                },
                true);
        }
    }
    auto run = x86::runSystem(parsed.value(), sys);
    if (!run) return std::cerr << "x86run : chargement refuse : " << run.error() << '\n', kExitLoad;
    const x86::SystemRunResult& r = run.value();
    const double mips = r.seconds > 0 ? static_cast<double>(r.instructions) / r.seconds / 1e6 : 0.0;
    std::cerr << std::format("[x86] {} : {} instructions en {:.4f} s ({:.1f} MIPS), {} appels systeme, {} blocs decodes\n",
                             x86::toString(r.stop.reason), r.instructions, r.seconds, mips, r.syscalls, r.blocks);
    if (r.threads.size() > 1 || r.cores > 1) {
        std::string perCore;
        for (std::size_t i = 0; i < r.coreInstructions.size(); ++i) {
            perCore += std::format("{}{}", i ? " / " : "", r.coreInstructions[i]);
        }
        std::cerr << std::format("[x86] {} thread(s) (au plus {} simultanes), {} coeur(s) {}, {} quanta ; "
                                 "instructions par coeur : {}\n",
                                 r.threads.size(), r.peakThreads, r.cores, r.parallel ? "en parallele" : "sequentiels",
                                 r.rounds, perCore);
    }
    if (r.jitActive) {
        const x86::jit::Stats& j = r.jit;
        std::cerr << std::format(
            "[jit] {} blocs traduits ({} instructions, {} Kio de code, {:.4f} s de traduction), {} refuses ; "
            "{:.1f} % des instructions executees en code traduit, {} entrees, {} chainages, {} sorties sur defaut "
            "de TLB\n",
            j.blocks, j.instructions, j.codeBytes / 1024, j.compileSeconds, j.rejected,
            r.instructions ? 100.0 * static_cast<double>(j.executed) / static_cast<double>(r.instructions) : 0.0,
            j.entries, j.links, j.misses);
    }
    if (r.peakMappedBytes) std::cerr << std::format("[x86] memoire reservee par map() : au plus {} octets\n", r.peakMappedBytes);
    if (args.flag("--profile")) {
        const x86::SystemProfile& p = r.profile;
        std::cerr << std::format(
            "[profil] {} tours, {} quanta executes (dont {} interrompus par un appel differe), {} creneaux de coeur "
            "inoccupes, {} changements de thread\n"
            "[profil] appels systeme : {} immediats, {} differes (traites entre deux quanta)\n"
            "[profil] temps : {:.4f} s dans les tours, {:.4f} s entre les tours ; coeurs : {:.4f} s d'execution, "
            "{:.4f} s d'attente (barrieres, inactivite, arrets globaux)\n"
            "[profil] arrets globaux de tous les coeurs : {} ({:.4f} s)\n",
            p.rounds, p.quanta, p.pausedQuanta, p.idleCoreQuanta, p.threadSwitches, p.immediateCalls, p.deferredCalls,
            p.roundSeconds, p.coordinatorSeconds, p.coreBusySeconds, p.coreWaitSeconds, p.worldStops,
            p.worldStopSeconds);
        static constexpr const char* kNames[x86::sys::kCallCount] = {"exit", "putchar", "puts", "map", "unmap", "protect", "clock",
                                                   "set_fs_base", "thread_create", "thread_exit", "thread_join",
                                                   "futex_wait", "futex_wake", "yield", "thread_id", "core_count",
                                                   "gpu_submit"};
        std::string calls;
        for (std::size_t i = 0; i < p.callsByNumber.size(); ++i) {
            if (p.callsByNumber[i]) calls += std::format(" {}={}", kNames[i], p.callsByNumber[i]);
        }
        std::cerr << "[profil] appels par type :" << calls << '\n';
    }
    bool gpuMismatch = false;
    if (const gpu::GpuReport g = gpuProcessor->report(); g.submissions) {
        std::cerr << std::format("[gpu] mode {}{} : {} soumission(s), {} paquet(s), {} triangle(s), {} refusee(s)\n",
                                 gpu::toString(g.mode), g.device.empty() ? "" : " (Vulkan : " + g.device + ")",
                                 g.submissions, g.packets, g.triangles, g.rejected);
        std::cerr << std::format("[gpu] temps : reference {:.4f} s, Vulkan {:.4f} s ; {} octets televerses, {} relus\n",
                                 g.referenceSeconds, g.vulkanSeconds, g.uploadedBytes, g.downloadedBytes);
        if (g.rdnaProgramsLoaded) {
            std::cerr << std::format("[gpu] RDNA 2 : {} programme(s) charge(s) ({} instructions decodees){}\n",
                                     g.rdnaProgramsLoaded, g.rdnaInstructions,
                                     g.mode == gpu::Mode::Reference ? ""
                                     : g.exactFma ? " ; multiplication-addition fusionnee traduite exactement (doubles)"
                                                  : " ; multiplication-addition fusionnee laissee a Fma (sans doubles)");
            if (g.rdnaComputeLoaded) {
                std::cerr << std::format("[gpu] RDNA 2, calcul : {} shader(s) de calcul charge(s), {} lancement(s), {} groupe(s)\n",
                                         g.rdnaComputeLoaded, g.rdnaDispatches, g.rdnaGroups);
            }
            if (g.rdnaGraphicsLoaded) {
                std::cerr << std::format("[gpu] RDNA 2, graphique : {} shader(s) de sommets ou de pixels charge(s), {} dessin(s) "
                                         "dont {} DRAW_RDNA_3D et {} DRAW_RDNA_MRT ({} indexe(s), {} avec elimination "
                                         "des faces), {} triangle(s)\n",
                                         g.rdnaGraphicsLoaded, g.rdnaDraws, g.rdnaDraws3d, g.rdnaDrawsMrt, g.rdnaIndexedDraws,
                                         g.rdnaCulledDraws, g.rdnaTriangles);
                const gpu::ClipStats& c = g.clipReference;
                if (g.mode != gpu::Mode::Vulkan && c.triangles) {
                    std::cerr << std::format("[gpu] decoupage (volume de vue, bande de garde, reference) : {} triangle(s) : {} "
                                             "entier(s), {} decoupe(s) en {} triangle(s), {} rejete(s), {} ecarte(s) ; {} "
                                             "triangle(s) elimine(s) (faces)\n",
                                             c.triangles, c.inside, c.clipped, c.produced, c.rejected, c.dropped, c.culled);
                }
                if (g.vulkanStatistics) {
                    std::cerr << std::format("[gpu] decoupage (statistiques du pipeline Vulkan) : {} primitive(s) a "
                                             "l'etage de decoupage, {} en sortie\n",
                                             g.vulkanClippingInvocations, g.vulkanClippingPrimitives);
                }
            }
        }
        if (g.programsLoaded || g.frames) {
            std::cerr << std::format("[gpu] shaders : {} programme(s) charge(s), {} dessin(s) ({} triangles) ; {} image(s) "
                                     "presentee(s){}\n",
                                     g.programsLoaded, g.programDraws, g.shadedTriangles, g.frames,
                                     g.mode == gpu::Mode::Reference
                                         ? std::string{}
                                         : std::format(" ; traduction en SPIR-V et pipelines Vulkan : {:.4f} s",
                                                       g.translationSeconds));
        }
        for (const std::string& e : g.errors) std::cerr << "[gpu] commande refusee : " << e << '\n';
        if (g.mode == gpu::Mode::Compare) {
            std::cerr << std::format("[gpu] comparaison pixel a pixel (Vulkan / reference) : {} comparaison(s), {} pixels, "
                                     "{} different(s) dont {} sur les surfaces exactes (ni couleurs interpolees ni "
                                     "shaders flottants), ecart max {} (shaders flottants : {})\n",
                                     g.comparisons, g.comparedPixels, g.differingPixels, g.differingPixelsExact,
                                     g.maxDifference, g.maxDifferenceFloat);
            if (g.depthDifferingPixels || std::any_of(g.surfaces.begin(), g.surfaces.end(), [](const auto& c) { return c.depth; })) {
                std::cerr << std::format("[gpu] profondeur (float32, compte a part) : {} pixel(s) different(s), {} ulp au plus, "
                                         "{:.3g} en valeur absolue au plus\n",
                                         g.depthDifferingPixels, g.depthMaxUlp, g.depthMaxAbsolute);
            }
            for (const auto& c : g.surfaces) {
                const std::string gap = c.depth ? std::format("{} pixel(s) different(s), {} ulp au plus ({:.3g} en valeur absolue)",
                                                              c.differing, c.maxUlp, c.maxAbsolute)
                                                : std::format("{} pixel(s) different(s), ecart max {}", c.differing, c.maxDifference);
                std::cerr << std::format("[gpu]   surface {} ({}x{}{}{}{}) : {}\n", c.id, c.width, c.height,
                                         c.smooth ? ", couleurs interpolees" : "", c.floats ? ", shaders flottants" : "",
                                         c.depth ? ", profondeur float32" : "", c.differing == 0 ? std::string("IDENTIQUE") : gap);
            }
            gpuMismatch = g.differingPixelsExact > 0;
        }
        if (auto dir = args.option("--gpu-dump")) {
            std::error_code ec;
            std::filesystem::create_directories(*dir, ec);
            for (const gpu::SurfaceImages& im : gpuProcessor->images()) {
                auto save = [&](const std::vector<uint8_t>& px, const std::string& suffix) {
                    if (px.empty()) return;
                    const auto path = std::filesystem::path(*dir) / std::format("surface{}{}.png", im.id, suffix);
                    if (const std::string err = gpu::writePng(path, im.width, im.height, px); !err.empty()) {
                        std::cerr << "[gpu] " << err << '\n';
                    } else {
                        std::cerr << "[gpu] image : " << path.string() << '\n';
                    }
                };
                const bool both = !im.reference.empty() && !im.vulkan.empty();
                save(im.reference, both ? "-reference" : "");
                save(im.vulkan, both ? "-vulkan" : "");
                if (both) {  // differences in red on a dimmed reference
                    std::vector<uint8_t> diff(im.reference.size());
                    for (std::size_t i = 0; i + 3 < diff.size(); i += 4) {
                        const bool d = std::memcmp(&im.reference[i], &im.vulkan[i], 4) != 0;
                        diff[i] = d ? 255 : static_cast<uint8_t>(im.reference[i] / 4);
                        diff[i + 1] = d ? 0 : static_cast<uint8_t>(im.reference[i + 1] / 4);
                        diff[i + 2] = d ? 0 : static_cast<uint8_t>(im.reference[i + 2] / 4);
                        diff[i + 3] = 255;
                    }
                    save(diff, "-ecarts");
                }
            }
        }
    }
    switch (r.stop.reason) {
        case x86::StopReason::Exited:
            std::cerr << std::format("[x86] code de sortie : {}\n", r.stop.exitCode);
            if (gpuMismatch) {
                std::cerr << "[gpu] images DIFFERENTES sur des surfaces exactes (ni couleurs interpolees ni shaders flottants)\n";
                return kExitMismatch;
            }
            return static_cast<int>(r.stop.exitCode & 0xFF);
        case x86::StopReason::InstructionLimit:
            std::cerr << std::format("[x86] arret a 0x{:X} : budget de {} instructions epuise\n", r.stop.address,
                                     sys.maxInstructions);
            return kExitTimeout;
        default:
            std::cerr << "[x86] " << r.stop.message << '\n';
            if (r.threads.size() > 1) {
                for (const auto& t : r.threads) {
                    std::cerr << std::format("[x86]   thread {} : {}, {} instructions\n", t.id, t.state, t.instructions);
                }
            }
            if (!r.trace.empty()) {
                std::cerr << "[x86] dernieres instructions executees :\n";
                for (uint64_t a : r.trace) std::cerr << std::format("       0x{:X}\n", a);
            }
            return r.stop.reason == x86::StopReason::Unsupported ? kExitUnsupported : kExitFault;
    }
}

// Mixed ALU / memory / branch loop on every guest core (never terminates).
// Core 0 starts the secondary cores; each core works on its own cache line.
constexpr const char* kBenchSource = R"(
    .title "bench"
    _start: LA r1, SYSINFO_CORE_COUNT
            LD64 r10, [r1]
            LI r2, 1
    start:  BGE r2, r10, go
            LA r3, SMP_START_PC
            LA r4, go
            ST64 r4, [r3]
            LA r4, SYSINFO_RAM_SIZE
            LD64 r4, [r4]
            SHLI r5, r2, 16
            SUB r4, r4, r5
            LA r3, SMP_START_SP
            ST64 r4, [r3]
            LA r3, SMP_START
            ST64 r2, [r3]
            ADDI r2, r2, 1
            JMP start
    go:     MFCR r9, cr5
            SHLI r9, r9, 6
            LA r1, buffer
            ADD r1, r1, r9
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
    .align 64
    buffer: .space 64 * MAX_CORES
)";

struct BenchResult {
    double seconds = 0;
    uint64_t instructions = 0;
};

BenchResult runBench(unsigned cores, uint64_t cycles, uint64_t quantum, const host::EmulationThreadPolicy& policy) {
    const auto asmResult = emu::pvx::assemble(kBenchSource);
    emu::MachineConfig cfg;
    cfg.cores = cores;
    cfg.smpQuantum = quantum;
    cfg.parallel = cores > 1;
    cfg.workerThreadSetup = [policy](unsigned core) { return host::tuneEmulationThread(core, policy); };
    emu::Machine machine(cfg);
    machine.load(asmResult.image);
    host::tuneEmulationThread(0, policy);
    const auto t0 = std::chrono::steady_clock::now();
    const auto r = machine.run(cycles);
    BenchResult b;
    b.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    b.instructions = r.instructions;
    return b;
}

int cmdBench(const Args& args) {
    uint64_t cycles = 200'000'000;
    if (auto v = args.option("--cycles")) {
        auto n = parseNumber(*v);
        if (!n || *n == 0) return std::cerr << "--cycles invalide\n", kExitUsage;
        cycles = *n;
    }
    const host::CpuTopology topo = host::queryCpuTopology();
    unsigned cores = std::min<unsigned>(emu::abi::kMaxCores, std::max(1U, topo.performanceCores > 1 ? topo.performanceCores - 1 : 1));
    if (auto v = args.option("--cores")) {
        auto n = parseNumber(*v);
        if (!n || *n == 0 || *n > emu::abi::kMaxCores) return std::cerr << "--cores invalide (1..8)\n", kExitUsage;
        cores = static_cast<unsigned>(*n);
    }
    uint64_t quantum = emu::MachineConfig{}.smpQuantum;
    if (auto v = args.option("--quantum")) {
        auto n = parseNumber(*v);
        if (!n || *n < 100) return std::cerr << "--quantum invalide (>= 100)\n", kExitUsage;
        quantum = *n;
    }
    host::EmulationThreadPolicy policy;
    policy.processors = host::preferredProcessors(topo, cores);

    std::cout << std::format("Hote : {} - {} coeurs physiques / {} logiques{}\n", diag::queryHostSystemInfo().cpuBrand,
                             topo.physicalCores, topo.logicalProcessors,
                             topo.hybrid ? std::format(" (hybride : {} P + {} E)", topo.performanceCores, topo.efficiencyCores) : "");
    const BenchResult one = runBench(1, cycles, quantum, policy);
    const double mipsOne = static_cast<double>(one.instructions) / one.seconds / 1e6;
    std::cout << std::format("  1 coeur invite   : {:>8.1f} MIPS ({} instructions en {:.3f} s)\n", mipsOne, one.instructions,
                             one.seconds);
    if (cores > 1) {
        const BenchResult many = runBench(cores, cycles, quantum, policy);
        const double mips = static_cast<double>(many.instructions) / many.seconds / 1e6;
        std::cout << std::format("  {} coeurs invites : {:>8.1f} MIPS au total ({} threads hote en parallele) -> acceleration x{:.2f}\n",
                                 cores, mips, cores, mips / mipsOne);
    }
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
    const host::CpuTopology topo = host::queryCpuTopology();
    std::cout << std::format("Topologie     : {} coeurs physiques, {} logiques{}{} [{}]\n", topo.physicalCores,
                             topo.logicalProcessors, topo.smt ? ", SMT" : "",
                             topo.hybrid ? std::format(", hybride {} P + {} E", topo.performanceCores, topo.efficiencyCores) : "",
                             topo.source);
    const host::LargePageSupport lp = host::queryLargePageSupport();
    std::cout << std::format("Pages larges  : {} ({} Kio)\n", lp.reason, lp.pageSize / 1024);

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

    std::cout << "\nProfil recommande pour ce PC (mesure de l'interpreteur pendant 0,3 s) :\n";
    const host::HardwareRecommendation rec =
        host::recommendConfig(EmulatorConfig{}, h, topo, vk, host::measureInterpreterCyclesPerSecond(0.3));
    for (const auto& reason : rec.reasons) std::cout << "  - " << reason << '\n';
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
    const Args args = parseArgs(argc, argv, 2, {"--max-cycles", "--hz", "--ram", "--trace", "--cycles", "--cores", "--quantum", "-o",
                                                       "--base", "--max", "--timeout", "--jit-threshold",
                                                       "--gpu", "--gpu-dump", "--gpu-frames"});
    int code = kExitUsage;
    if (cmd == "run") code = cmdRun(args);
    else if (cmd == "asm") code = cmdAsm(args);
    else if (cmd == "disasm") code = cmdDisasm(args);
    else if (cmd == "probe") code = cmdProbe(args);
    else if (cmd == "elf") code = cmdElf(args);
    else if (cmd == "x86dis") code = cmdX86Dis(args);
    else if (cmd == "x86run") code = cmdX86Run(args);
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
