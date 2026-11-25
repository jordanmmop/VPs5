#include "x86/X86Program.h"

#include <chrono>
#include <format>

namespace ps5v::x86 {

void handleTestAbiSyscall(X86Interpreter& cpu, std::string& output, const std::function<void(std::string_view)>& live) {
    CpuState& st = cpu.state();
    const uint64_t number = st.gpr[reg::RAX];
    const uint64_t arg = st.gpr[reg::RDI];
    auto emit = [&](std::string_view text) {
        if (output.size() + text.size() > kMaxOutput) {
            cpu.fail(std::format("sortie console limitee a {} octets", kMaxOutput));
        }
        output.append(text);
        if (live) live(text);
    };
    switch (number) {
        case testabi::Exit:
            cpu.requestExit(static_cast<int64_t>(arg));
            return;
        case testabi::PutChar: {
            const char c = static_cast<char>(arg & 0xFF);
            emit(std::string_view(&c, 1));
            st.gpr[reg::RAX] = 0;
            return;
        }
        case testabi::Puts: {
            std::string text;
            for (uint64_t i = 0;; ++i) {
                if (i >= kMaxOutput) cpu.fail("puts : chaine sans terminateur nul (plus de 1 Mio)");
                uint8_t ch = 0;
                if (!cpu.memory().read(arg + i, ch)) {
                    cpu.fail(std::format("puts : chaine illisible ({})", emu::describe(cpu.memory().lastFault())));
                }
                if (ch == 0) break;
                text.push_back(static_cast<char>(ch));
            }
            emit(text);
            st.gpr[reg::RAX] = 0;
            return;
        }
        default:
            cpu.fail(std::format("appel systeme {} inconnu (ABI de test du projet : 0 exit, 1 putchar, 2 puts)", number));
    }
}

Result<ProgramRunResult> runProgram(const loader::ElfImage& image, const ProgramRunOptions& options) {
    using R = Result<ProgramRunResult>;
    emu::GuestMemory memory;
    const uint64_t base = image.positionIndependent() ? options.pieBase : 0;
    auto loaded = loader::mapIntoMemory(image, memory, base);
    if (!loaded) return R::fail(loaded.error());
    const uint64_t stackSize = (options.stackSize + emu::GuestMemory::kPageSize - 1) & ~(emu::GuestMemory::kPageSize - 1);
    if (stackSize == 0 || stackSize > (1ULL << 30)) return R::fail("taille de pile invalide (1 Gio au plus)");
    try {
        memory.mapRam("pile x86-64", kStackTop - stackSize, stackSize, emu::perm::RW);
    } catch (const std::exception& e) {
        return R::fail(std::format("pile impossible a placer : {}", e.what()));
    }

    X86Interpreter cpu(memory);
    CpuState& st = cpu.state();
    st.rip = loaded.value().entry;
    st.gpr[reg::RSP] = kStackTop - 8;  // [RSP] = 0: fake return address

    ProgramRunResult result;
    result.base = base;
    result.entry = loaded.value().entry;
    cpu.setTraceDepth(options.traceDepth);
    cpu.setSyscallHandler([&](X86Interpreter& c) {
        ++result.syscalls;
        handleTestAbiSyscall(c, result.output, options.onOutput);
    });
    const auto t0 = std::chrono::steady_clock::now();
    result.stop = cpu.run(options.maxInstructions);
    result.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    result.instructions = cpu.instructionsExecuted();
    result.blocks = cpu.cachedBlocks();
    result.trace = cpu.recentInstructions();
    result.finalState = cpu.state();
    return R::ok(std::move(result));
}

}  // namespace ps5v::x86
