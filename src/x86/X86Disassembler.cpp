#include "x86/X86Disassembler.h"

#include <Zydis/Zydis.h>

#include <algorithm>
#include <cstring>
#include <format>

namespace ps5v::x86 {
namespace {

constexpr uint64_t kShfExecInstr = 0x4;
constexpr uint32_t kShtProgbits = 1;

// LEA only computes an address: like llvm-objdump (and the Intel SDM), do not
// print an operand size ("qword ptr") on its memory operand.
ZydisFormatterFunc gDefaultPrintTypecast = nullptr;

ZyanStatus printTypecast(const ZydisFormatter* formatter, ZydisFormatterBuffer* buffer,
                         ZydisFormatterContext* context) {
    if (context->operand->type == ZYDIS_OPERAND_TYPE_MEMORY && context->operand->mem.type == ZYDIS_MEMOP_TYPE_AGEN) {
        return ZYAN_STATUS_SUCCESS;
    }
    return gDefaultPrintTypecast(formatter, buffer, context);
}

struct ZydisContext {
    ZydisDecoder decoder{};
    ZydisFormatter formatter{};
    ZydisContext() {
        ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);
        ZydisFormatterInit(&formatter, ZYDIS_FORMATTER_STYLE_INTEL);
        // Close to llvm-objdump: explicit operand sizes, RIP-relative operands
        // kept relative, lower-case hex without padding.
        ZydisFormatterSetProperty(&formatter, ZYDIS_FORMATTER_PROP_FORCE_SIZE, ZYAN_TRUE);
        ZydisFormatterSetProperty(&formatter, ZYDIS_FORMATTER_PROP_FORCE_RELATIVE_RIPREL, ZYAN_TRUE);
        ZydisFormatterSetProperty(&formatter, ZYDIS_FORMATTER_PROP_HEX_UPPERCASE, ZYAN_FALSE);
        ZydisFormatterSetProperty(&formatter, ZYDIS_FORMATTER_PROP_ADDR_PADDING_ABSOLUTE, ZYDIS_PADDING_DISABLED);
        ZydisFormatterSetProperty(&formatter, ZYDIS_FORMATTER_PROP_ADDR_PADDING_RELATIVE, ZYDIS_PADDING_DISABLED);
        ZydisFormatterSetProperty(&formatter, ZYDIS_FORMATTER_PROP_DISP_PADDING, ZYDIS_PADDING_DISABLED);
        ZydisFormatterSetProperty(&formatter, ZYDIS_FORMATTER_PROP_IMM_PADDING, ZYDIS_PADDING_DISABLED);
        // Sign-extended immediates as signed values ("and rcx, -0x80").
        ZydisFormatterSetProperty(&formatter, ZYDIS_FORMATTER_PROP_IMM_SIGNEDNESS, ZYDIS_SIGNEDNESS_SIGNED);
        const void* hook = reinterpret_cast<const void*>(&printTypecast);
        ZydisFormatterSetHook(&formatter, ZYDIS_FORMATTER_FUNC_PRINT_TYPECAST, &hook);  // returns the previous one
        gDefaultPrintTypecast = reinterpret_cast<ZydisFormatterFunc>(hook);
    }
};

const ZydisContext& context() {
    static const ZydisContext ctx;  // Zydis decoder/formatter are immutable after init
    return ctx;
}

}  // namespace

std::vector<Instruction> disassemble(std::span<const uint8_t> code, uint64_t address, std::size_t maxInstructions) {
    const ZydisContext& z = context();
    std::vector<Instruction> out;
    std::size_t offset = 0;
    while (offset < code.size() && out.size() < maxInstructions) {
        Instruction ins;
        ins.address = address + offset;
        ZydisDecodedInstruction decoded;
        ZydisDecodedOperand operands[ZYDIS_MAX_OPERAND_COUNT];
        if (ZYAN_SUCCESS(ZydisDecoderDecodeFull(&z.decoder, code.data() + offset, code.size() - offset, &decoded,
                                                operands))) {
            // The multi-byte NOP (0F 1F /0) encodes a register operand that has no
            // effect; the Intel SDM writes it "NOP r/m", like llvm-objdump.
            if (decoded.mnemonic == ZYDIS_MNEMONIC_NOP && decoded.operand_count_visible > 1) {
                decoded.operand_count_visible = 1;
            }
            char buffer[256] = {};
            ins.length = decoded.length;
            ins.mnemonic = ZydisMnemonicGetString(decoded.mnemonic);
            if (ZYAN_SUCCESS(ZydisFormatterFormatInstruction(&z.formatter, &decoded, operands,
                                                             decoded.operand_count_visible, buffer, sizeof(buffer),
                                                             ins.address, ZYAN_NULL))) {
                ins.valid = true;
                ins.text = buffer;
            } else {
                ins.text = ins.mnemonic + " (formatage impossible)";
            }
        } else {
            ins.length = 1;  // like objdump: show the byte and resynchronise on the next one
            ins.text = std::format(".byte 0x{:02x}", code[offset]);
            ins.mnemonic = "(invalide)";
        }
        std::memcpy(ins.bytes.data(), code.data() + offset, ins.length);
        offset += ins.length;
        out.push_back(std::move(ins));
    }
    return out;
}

std::vector<CodeRange> disassembleExecutable(const loader::ElfImage& image, uint64_t bias) {
    std::vector<CodeRange> ranges;
    for (const loader::ElfSection& s : image.sections) {
        if (s.type != kShtProgbits || !(s.flags & kShfExecInstr) || s.size == 0) continue;
        if (s.offset > image.bytes.size() || s.size > image.bytes.size() - s.offset) continue;
        const auto code = std::span<const uint8_t>(image.bytes).subspan(static_cast<std::size_t>(s.offset),
                                                                         static_cast<std::size_t>(s.size));
        ranges.push_back({s.name, bias + s.addr, disassemble(code, bias + s.addr)});
    }
    if (!ranges.empty()) return ranges;
    for (std::size_t i = 0; i < image.segments.size(); ++i) {
        const loader::ElfSegment& seg = image.segments[i];
        if (seg.type != loader::elf::PT_LOAD || !(seg.flags & loader::elf::PF_X) || seg.fileSize == 0) continue;
        const auto code = image.contentsAt(seg.vaddr, seg.fileSize);
        ranges.push_back({std::format("segment {}", i), bias + seg.vaddr, disassemble(code, bias + seg.vaddr)});
    }
    return ranges;
}

std::string bytesToHex(const Instruction& ins) {
    std::string out;
    for (uint8_t i = 0; i < ins.length; ++i) {
        if (i) out.push_back(' ');
        out += std::format("{:02x}", ins.bytes[i]);
    }
    return out;
}

const char* decoderVersion() {
#if defined(PS5V_ZYDIS_RELEASE)
    return "Zydis " PS5V_ZYDIS_RELEASE;  // pinned source release (see cmake/Dependencies.cmake)
#else
    static const std::string v = [] {
        const ZyanU64 version = ZydisGetVersion();
        return std::format("Zydis {}.{}.{}", ZYDIS_VERSION_MAJOR(version), ZYDIS_VERSION_MINOR(version),
                           ZYDIS_VERSION_PATCH(version));
    }();
    return v.c_str();
#endif
}

}  // namespace ps5v::x86
