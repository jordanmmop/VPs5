#include "x86/X86Program.h"

#include <format>

#include "x86/X86System.h"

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
    // One thread on one core: the system layer (X86System) in sequential mode.
    SystemConfig cfg;
    cfg.cores = 1;
    cfg.parallel = false;
    cfg.quantum = options.maxInstructions;
    cfg.maxInstructions = options.maxInstructions;
    cfg.pieBase = options.pieBase;
    cfg.mainStackSize = options.stackSize;
    cfg.traceDepth = options.traceDepth;
    cfg.onOutput = options.onOutput;
    auto run = runSystem(image, cfg);
    if (!run) return Result<ProgramRunResult>::fail(run.error());
    SystemRunResult& r = run.value();
    ProgramRunResult result;
    result.stop = std::move(r.stop);
    result.output = std::move(r.output);
    result.instructions = r.instructions;
    result.syscalls = r.syscalls;
    result.seconds = r.seconds;
    result.base = r.base;
    result.entry = r.entry;
    result.blocks = r.blocks;
    result.trace = std::move(r.trace);
    result.finalState = r.finalState;
    return Result<ProgramRunResult>::ok(std::move(result));
}

}  // namespace ps5v::x86
