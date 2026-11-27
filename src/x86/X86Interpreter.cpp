#include "x86/X86Interpreter.h"

#include <Zydis/Zydis.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <format>
#include <limits>
#include <type_traits>
#include <unordered_map>

#include "x86/X86Disassembler.h"

namespace ps5v::x86 {

std::string_view toString(StopReason reason) {
    switch (reason) {
        case StopReason::None: return "en cours";
        case StopReason::Exited: return "termine";
        case StopReason::Fault: return "faute";
        case StopReason::Unsupported: return "instruction non prise en charge";
        case StopReason::InstructionLimit: return "budget d'instructions epuise";
        case StopReason::Paused: return "en pause (appel systeme)";
        case StopReason::Interrupted: return "interrompu";
    }
    return "?";
}

namespace {

// ---------------------------------------------------------------------------
// Decoded form (compact, independent of Zydis once built)
// ---------------------------------------------------------------------------
constexpr uint8_t kNoReg = 0xFF;

enum class OpKind : uint8_t { None, Gpr, GprHigh8, Vec, Mem, Imm };

struct Operand {
    OpKind kind = OpKind::None;
    uint8_t size = 0;  // bytes
    uint8_t reg = 0;   // GPR / vector register index
    uint8_t base = kNoReg;
    uint8_t index = kNoReg;
    uint8_t scale = 0;
    bool addr32 = false;  // 0x67 prefix: effective address truncated to 32 bits
    uint8_t segment = 0;  // 0 none, 1 FS, 2 GS (base added to the effective address)
    uint64_t disp = 0;    // absolute address for RIP-relative operands
    uint64_t imm = 0;     // sign-extended when signed; absolute target for relative branches
};

enum class Status : uint8_t { Ok, Invalid, Unsupported };

struct Insn {
    uint64_t address = 0;
    uint64_t next = 0;
    ZydisMnemonic mnemonic = ZYDIS_MNEMONIC_INVALID;
    Status status = Status::Ok;
    uint8_t length = 0;
    uint8_t count = 0;     // visible operands
    uint8_t opWidth = 0;   // operand width in bytes (instruction attribute)
    uint8_t vlen = 0;      // VEX vector length in bytes (16 / 32), 0 otherwise
    int8_t cond = -1;      // condition code for Jcc / SETcc / CMOVcc
    bool locked = false;   // lock prefix (or xchg with memory): atomic read-modify-write
    char condKind = 0;     // 'j', 's' or 'c' (jcc / setcc / cmovcc)
    std::array<Operand, 4> op{};
    std::string note;      // why the instruction is unsupported (rare)
};

struct Block {
    std::vector<Insn> insns;
    // Successor cache (block chaining): the last two blocks reached from this
    // one, so that loops do not go through the hash table.
    std::array<uint64_t, 2> nextAddress{~0ULL, ~0ULL};
    std::array<const Block*, 2> next{nullptr, nullptr};
    uint8_t nextVictim = 0;
    bool cached = false;
    // Dynamic recompilation (X86Jit.h): translated prefix of the block.
    const jit::Block* jit = nullptr;
    uint32_t hits = 0;
    bool jitTried = false;
};

// A guest-visible stop raised while executing an instruction.
struct GuestStop {
    StopReason reason;
    std::string message;
};

[[noreturn]] void stop(StopReason reason, std::string message) { throw GuestStop{reason, std::move(message)}; }
[[noreturn]] void unsupported(std::string why) { stop(StopReason::Unsupported, std::move(why)); }

constexpr uint64_t maskOf(unsigned size) { return size >= 8 ? ~0ULL : (1ULL << (size * 8)) - 1; }
constexpr uint64_t signOf(unsigned size) { return 1ULL << (size * 8 - 1); }
constexpr uint64_t sext(uint64_t v, unsigned size) {
    if (size >= 8) return v;
    const unsigned shift = 64 - size * 8;
    return static_cast<uint64_t>(static_cast<int64_t>(v << shift) >> shift);
}

constexpr std::array<uint8_t, 256> kParity = [] {
    std::array<uint8_t, 256> t{};
    for (unsigned i = 0; i < 256; ++i) t[i] = (std::popcount(i) & 1) == 0 ? static_cast<uint8_t>(flags::PF) : 0;
    return t;
}();

inline uint64_t szp(uint64_t r, unsigned size) {
    uint64_t f = kParity[r & 0xFF];
    if ((r & maskOf(size)) == 0) f |= flags::ZF;
    if (r & signOf(size)) f |= flags::SF;
    return f;
}

// 64 x 64 -> 128 bits without compiler-specific types.
uint64_t mulU128(uint64_t a, uint64_t b, uint64_t& lo) {
    const uint64_t a0 = a & 0xFFFFFFFFULL, a1 = a >> 32, b0 = b & 0xFFFFFFFFULL, b1 = b >> 32;
    const uint64_t p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
    const uint64_t mid = (p00 >> 32) + (p01 & 0xFFFFFFFFULL) + (p10 & 0xFFFFFFFFULL);
    lo = (mid << 32) | (p00 & 0xFFFFFFFFULL);
    return p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
}
uint64_t mulS128(uint64_t a, uint64_t b, uint64_t& lo) {
    uint64_t hi = mulU128(a, b, lo);
    if (static_cast<int64_t>(a) < 0) hi -= b;
    if (static_cast<int64_t>(b) < 0) hi -= a;
    return hi;
}
// (hi:lo) / d with hi < d (quotient fits in 64 bits).
uint64_t divU128(uint64_t hi, uint64_t lo, uint64_t d, uint64_t& rem) {
    uint64_t r = hi, q = 0;
    for (int i = 63; i >= 0; --i) {
        const bool top = (r >> 63) != 0;
        r = (r << 1) | ((lo >> i) & 1);
        q <<= 1;
        if (top || r >= d) {
            r -= d;
            q |= 1;
        }
    }
    rem = r;
    return q;
}

int8_t conditionOf(ZydisMnemonic m) {
    switch (m) {
        case ZYDIS_MNEMONIC_JO: case ZYDIS_MNEMONIC_SETO: case ZYDIS_MNEMONIC_CMOVO: return 0;
        case ZYDIS_MNEMONIC_JNO: case ZYDIS_MNEMONIC_SETNO: case ZYDIS_MNEMONIC_CMOVNO: return 1;
        case ZYDIS_MNEMONIC_JB: case ZYDIS_MNEMONIC_SETB: case ZYDIS_MNEMONIC_CMOVB: return 2;
        case ZYDIS_MNEMONIC_JNB: case ZYDIS_MNEMONIC_SETNB: case ZYDIS_MNEMONIC_CMOVNB: return 3;
        case ZYDIS_MNEMONIC_JZ: case ZYDIS_MNEMONIC_SETZ: case ZYDIS_MNEMONIC_CMOVZ: return 4;
        case ZYDIS_MNEMONIC_JNZ: case ZYDIS_MNEMONIC_SETNZ: case ZYDIS_MNEMONIC_CMOVNZ: return 5;
        case ZYDIS_MNEMONIC_JBE: case ZYDIS_MNEMONIC_SETBE: case ZYDIS_MNEMONIC_CMOVBE: return 6;
        case ZYDIS_MNEMONIC_JNBE: case ZYDIS_MNEMONIC_SETNBE: case ZYDIS_MNEMONIC_CMOVNBE: return 7;
        case ZYDIS_MNEMONIC_JS: case ZYDIS_MNEMONIC_SETS: case ZYDIS_MNEMONIC_CMOVS: return 8;
        case ZYDIS_MNEMONIC_JNS: case ZYDIS_MNEMONIC_SETNS: case ZYDIS_MNEMONIC_CMOVNS: return 9;
        case ZYDIS_MNEMONIC_JP: case ZYDIS_MNEMONIC_SETP: case ZYDIS_MNEMONIC_CMOVP: return 10;
        case ZYDIS_MNEMONIC_JNP: case ZYDIS_MNEMONIC_SETNP: case ZYDIS_MNEMONIC_CMOVNP: return 11;
        case ZYDIS_MNEMONIC_JL: case ZYDIS_MNEMONIC_SETL: case ZYDIS_MNEMONIC_CMOVL: return 12;
        case ZYDIS_MNEMONIC_JNL: case ZYDIS_MNEMONIC_SETNL: case ZYDIS_MNEMONIC_CMOVNL: return 13;
        case ZYDIS_MNEMONIC_JLE: case ZYDIS_MNEMONIC_SETLE: case ZYDIS_MNEMONIC_CMOVLE: return 14;
        case ZYDIS_MNEMONIC_JNLE: case ZYDIS_MNEMONIC_SETNLE: case ZYDIS_MNEMONIC_CMOVNLE: return 15;
        default: return -1;
    }
}

// The implemented subset. Anything else decodes as Status::Unsupported.
constexpr ZydisMnemonic kSupported[] = {
    // data movement
    ZYDIS_MNEMONIC_MOV, ZYDIS_MNEMONIC_MOVZX, ZYDIS_MNEMONIC_MOVSX, ZYDIS_MNEMONIC_MOVSXD, ZYDIS_MNEMONIC_LEA,
    ZYDIS_MNEMONIC_PUSH, ZYDIS_MNEMONIC_POP, ZYDIS_MNEMONIC_XCHG, ZYDIS_MNEMONIC_CBW, ZYDIS_MNEMONIC_CWDE,
    ZYDIS_MNEMONIC_CDQE, ZYDIS_MNEMONIC_CWD, ZYDIS_MNEMONIC_CDQ, ZYDIS_MNEMONIC_CQO,
    // arithmetic and logic
    ZYDIS_MNEMONIC_ADD, ZYDIS_MNEMONIC_ADC, ZYDIS_MNEMONIC_SUB, ZYDIS_MNEMONIC_SBB, ZYDIS_MNEMONIC_CMP,
    ZYDIS_MNEMONIC_AND, ZYDIS_MNEMONIC_OR, ZYDIS_MNEMONIC_XOR, ZYDIS_MNEMONIC_TEST, ZYDIS_MNEMONIC_INC,
    ZYDIS_MNEMONIC_DEC, ZYDIS_MNEMONIC_NEG, ZYDIS_MNEMONIC_NOT, ZYDIS_MNEMONIC_SHL,
    ZYDIS_MNEMONIC_SHR, ZYDIS_MNEMONIC_SAR, ZYDIS_MNEMONIC_ROL, ZYDIS_MNEMONIC_ROR, ZYDIS_MNEMONIC_IMUL,
    ZYDIS_MNEMONIC_MUL, ZYDIS_MNEMONIC_DIV, ZYDIS_MNEMONIC_IDIV,
    // BMI1 / BMI2 / bit counting
    ZYDIS_MNEMONIC_MULX, ZYDIS_MNEMONIC_SHLX, ZYDIS_MNEMONIC_SHRX, ZYDIS_MNEMONIC_SARX, ZYDIS_MNEMONIC_RORX,
    ZYDIS_MNEMONIC_ANDN, ZYDIS_MNEMONIC_POPCNT, ZYDIS_MNEMONIC_LZCNT, ZYDIS_MNEMONIC_TZCNT,
    // control flow
    ZYDIS_MNEMONIC_JMP, ZYDIS_MNEMONIC_CALL, ZYDIS_MNEMONIC_RET, ZYDIS_MNEMONIC_LEAVE, ZYDIS_MNEMONIC_JRCXZ,
    ZYDIS_MNEMONIC_JO, ZYDIS_MNEMONIC_JNO, ZYDIS_MNEMONIC_JB, ZYDIS_MNEMONIC_JNB, ZYDIS_MNEMONIC_JZ,
    ZYDIS_MNEMONIC_JNZ, ZYDIS_MNEMONIC_JBE, ZYDIS_MNEMONIC_JNBE, ZYDIS_MNEMONIC_JS, ZYDIS_MNEMONIC_JNS,
    ZYDIS_MNEMONIC_JP, ZYDIS_MNEMONIC_JNP, ZYDIS_MNEMONIC_JL, ZYDIS_MNEMONIC_JNL, ZYDIS_MNEMONIC_JLE,
    ZYDIS_MNEMONIC_JNLE,
    ZYDIS_MNEMONIC_SETO, ZYDIS_MNEMONIC_SETNO, ZYDIS_MNEMONIC_SETB, ZYDIS_MNEMONIC_SETNB, ZYDIS_MNEMONIC_SETZ,
    ZYDIS_MNEMONIC_SETNZ, ZYDIS_MNEMONIC_SETBE, ZYDIS_MNEMONIC_SETNBE, ZYDIS_MNEMONIC_SETS, ZYDIS_MNEMONIC_SETNS,
    ZYDIS_MNEMONIC_SETP, ZYDIS_MNEMONIC_SETNP, ZYDIS_MNEMONIC_SETL, ZYDIS_MNEMONIC_SETNL, ZYDIS_MNEMONIC_SETLE,
    ZYDIS_MNEMONIC_SETNLE,
    ZYDIS_MNEMONIC_CMOVO, ZYDIS_MNEMONIC_CMOVNO, ZYDIS_MNEMONIC_CMOVB, ZYDIS_MNEMONIC_CMOVNB,
    ZYDIS_MNEMONIC_CMOVZ, ZYDIS_MNEMONIC_CMOVNZ, ZYDIS_MNEMONIC_CMOVBE, ZYDIS_MNEMONIC_CMOVNBE,
    ZYDIS_MNEMONIC_CMOVS, ZYDIS_MNEMONIC_CMOVNS, ZYDIS_MNEMONIC_CMOVP, ZYDIS_MNEMONIC_CMOVNP,
    ZYDIS_MNEMONIC_CMOVL, ZYDIS_MNEMONIC_CMOVNL, ZYDIS_MNEMONIC_CMOVLE, ZYDIS_MNEMONIC_CMOVNLE,
    // system / misc
    ZYDIS_MNEMONIC_XADD, ZYDIS_MNEMONIC_CMPXCHG, ZYDIS_MNEMONIC_MFENCE, ZYDIS_MNEMONIC_LFENCE, ZYDIS_MNEMONIC_SFENCE,
    ZYDIS_MNEMONIC_NOP, ZYDIS_MNEMONIC_ENDBR64, ZYDIS_MNEMONIC_PAUSE, ZYDIS_MNEMONIC_SYSCALL, ZYDIS_MNEMONIC_INT3,
    ZYDIS_MNEMONIC_UD2, ZYDIS_MNEMONIC_HLT,
    // AVX / AVX2 / FMA (VEX only)
    ZYDIS_MNEMONIC_VMOVAPS, ZYDIS_MNEMONIC_VMOVAPD, ZYDIS_MNEMONIC_VMOVDQA, ZYDIS_MNEMONIC_VMOVUPS,
    ZYDIS_MNEMONIC_VMOVUPD, ZYDIS_MNEMONIC_VMOVDQU, ZYDIS_MNEMONIC_VMOVSS, ZYDIS_MNEMONIC_VMOVSD,
    ZYDIS_MNEMONIC_VMOVD, ZYDIS_MNEMONIC_VMOVQ, ZYDIS_MNEMONIC_VZEROUPPER, ZYDIS_MNEMONIC_VZEROALL,
    ZYDIS_MNEMONIC_VPXOR, ZYDIS_MNEMONIC_VPAND, ZYDIS_MNEMONIC_VPANDN, ZYDIS_MNEMONIC_VPOR,
    ZYDIS_MNEMONIC_VXORPS, ZYDIS_MNEMONIC_VXORPD, ZYDIS_MNEMONIC_VANDPS, ZYDIS_MNEMONIC_VANDPD,
    ZYDIS_MNEMONIC_VANDNPS, ZYDIS_MNEMONIC_VANDNPD, ZYDIS_MNEMONIC_VORPS, ZYDIS_MNEMONIC_VORPD,
    ZYDIS_MNEMONIC_VPADDB, ZYDIS_MNEMONIC_VPADDW, ZYDIS_MNEMONIC_VPADDD, ZYDIS_MNEMONIC_VPADDQ,
    ZYDIS_MNEMONIC_VPSUBB, ZYDIS_MNEMONIC_VPSUBW, ZYDIS_MNEMONIC_VPSUBD, ZYDIS_MNEMONIC_VPSUBQ,
    ZYDIS_MNEMONIC_VADDPS, ZYDIS_MNEMONIC_VSUBPS, ZYDIS_MNEMONIC_VMULPS, ZYDIS_MNEMONIC_VDIVPS,
    ZYDIS_MNEMONIC_VADDPD, ZYDIS_MNEMONIC_VSUBPD, ZYDIS_MNEMONIC_VMULPD, ZYDIS_MNEMONIC_VDIVPD,
    ZYDIS_MNEMONIC_VADDSS, ZYDIS_MNEMONIC_VSUBSS, ZYDIS_MNEMONIC_VMULSS, ZYDIS_MNEMONIC_VDIVSS,
    ZYDIS_MNEMONIC_VADDSD, ZYDIS_MNEMONIC_VSUBSD, ZYDIS_MNEMONIC_VMULSD, ZYDIS_MNEMONIC_VDIVSD,
    ZYDIS_MNEMONIC_VFMADD132PS, ZYDIS_MNEMONIC_VFMADD213PS, ZYDIS_MNEMONIC_VFMADD231PS,
    ZYDIS_MNEMONIC_VFMADD132PD, ZYDIS_MNEMONIC_VFMADD213PD, ZYDIS_MNEMONIC_VFMADD231PD,
    ZYDIS_MNEMONIC_VFMADD132SS, ZYDIS_MNEMONIC_VFMADD213SS, ZYDIS_MNEMONIC_VFMADD231SS,
    ZYDIS_MNEMONIC_VFMADD132SD, ZYDIS_MNEMONIC_VFMADD213SD, ZYDIS_MNEMONIC_VFMADD231SD,
    ZYDIS_MNEMONIC_VBROADCASTSS, ZYDIS_MNEMONIC_VBROADCASTSD, ZYDIS_MNEMONIC_VPBROADCASTB,
    ZYDIS_MNEMONIC_VPBROADCASTW, ZYDIS_MNEMONIC_VPBROADCASTD, ZYDIS_MNEMONIC_VPBROADCASTQ,
    ZYDIS_MNEMONIC_VSHUFPS, ZYDIS_MNEMONIC_VSHUFPD, ZYDIS_MNEMONIC_VPSHUFD, ZYDIS_MNEMONIC_VMOVSHDUP,
    ZYDIS_MNEMONIC_VMOVSLDUP, ZYDIS_MNEMONIC_VEXTRACTF128, ZYDIS_MNEMONIC_VEXTRACTI128,
    ZYDIS_MNEMONIC_VINSERTF128, ZYDIS_MNEMONIC_VINSERTI128, ZYDIS_MNEMONIC_VCVTTSS2SI, ZYDIS_MNEMONIC_VCVTTSD2SI,
    ZYDIS_MNEMONIC_VCVTSI2SS, ZYDIS_MNEMONIC_VCVTSI2SD, ZYDIS_MNEMONIC_VUCOMISS, ZYDIS_MNEMONIC_VUCOMISD,
    ZYDIS_MNEMONIC_VCOMISS, ZYDIS_MNEMONIC_VCOMISD,
    ZYDIS_MNEMONIC_VPMULLW, ZYDIS_MNEMONIC_VPMULHW, ZYDIS_MNEMONIC_VPMULHUW, ZYDIS_MNEMONIC_VPMULLD,
    ZYDIS_MNEMONIC_VPSLLW, ZYDIS_MNEMONIC_VPSLLD, ZYDIS_MNEMONIC_VPSLLQ, ZYDIS_MNEMONIC_VPSRLW,
    ZYDIS_MNEMONIC_VPSRLD, ZYDIS_MNEMONIC_VPSRLQ, ZYDIS_MNEMONIC_VPSRAW, ZYDIS_MNEMONIC_VPSRAD,
    ZYDIS_MNEMONIC_VPMOVZXBW, ZYDIS_MNEMONIC_VPMOVZXBD, ZYDIS_MNEMONIC_VPMOVZXBQ, ZYDIS_MNEMONIC_VPMOVZXWD,
    ZYDIS_MNEMONIC_VPMOVZXWQ, ZYDIS_MNEMONIC_VPMOVZXDQ, ZYDIS_MNEMONIC_VPMOVSXBW, ZYDIS_MNEMONIC_VPMOVSXBD,
    ZYDIS_MNEMONIC_VPMOVSXBQ, ZYDIS_MNEMONIC_VPMOVSXWD, ZYDIS_MNEMONIC_VPMOVSXWQ, ZYDIS_MNEMONIC_VPMOVSXDQ,
    ZYDIS_MNEMONIC_VCVTDQ2PS, ZYDIS_MNEMONIC_VCVTTPS2DQ,
    // v0.5, added when compiled test programs needed them (see docs/x86-system.md)
    ZYDIS_MNEMONIC_VPUNPCKLQDQ, ZYDIS_MNEMONIC_VPCMPEQD, ZYDIS_MNEMONIC_VPCMPEQQ,
    // v0.7, required by tests/x86/src/vector.c (each validated by the differential test)
    ZYDIS_MNEMONIC_VPMULUDQ, ZYDIS_MNEMONIC_VPERMQ, ZYDIS_MNEMONIC_VPBLENDD, ZYDIS_MNEMONIC_VPCMPGTQ,
    ZYDIS_MNEMONIC_VBLENDVPS, ZYDIS_MNEMONIC_VCVTDQ2PD, ZYDIS_MNEMONIC_VPACKSSDW, ZYDIS_MNEMONIC_VPEXTRD,
};

bool isSupported(ZydisMnemonic m) { return std::find(std::begin(kSupported), std::end(kSupported), m) != std::end(kSupported); }

bool isVectorMnemonic(ZydisMnemonic m) {
    const char* s = ZydisMnemonicGetString(m);
    return s && s[0] == 'v';
}

// Control transfers (and stops) end a basic block.
bool endsBlock(const Insn& in) {
    if (in.status != Status::Ok) return true;
    const char* name = ZydisMnemonicGetString(in.mnemonic);
    if (name && name[0] == 'j') return true;  // jmp, jcc, jrcxz
    switch (in.mnemonic) {
        case ZYDIS_MNEMONIC_CALL: case ZYDIS_MNEMONIC_RET: case ZYDIS_MNEMONIC_SYSCALL: case ZYDIS_MNEMONIC_INT3:
        case ZYDIS_MNEMONIC_UD2: case ZYDIS_MNEMONIC_HLT:
            return true;
        default: return false;
    }
}

const ZydisDecoder& decoder() {
    static const ZydisDecoder d = [] {
        ZydisDecoder dec;
        ZydisDecoderInit(&dec, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);
        return dec;
    }();
    return d;
}

// GPR id as seen by Zydis -> (kind, index).
bool convertRegister(ZydisRegister r, Operand& o) {
    const ZydisRegisterClass cls = ZydisRegisterGetClass(r);
    const int id = ZydisRegisterGetId(r);
    switch (cls) {
        case ZYDIS_REGCLASS_GPR8:
            if (id >= 4 && id <= 7) {  // AH, CH, DH, BH
                o.kind = OpKind::GprHigh8;
                o.reg = static_cast<uint8_t>(id - 4);
            } else {
                o.kind = OpKind::Gpr;
                o.reg = static_cast<uint8_t>(id >= 8 ? id - 4 : id);  // SPL..DIL = 8..11, R8B.. = 12..
            }
            return true;
        case ZYDIS_REGCLASS_GPR16:
        case ZYDIS_REGCLASS_GPR32:
        case ZYDIS_REGCLASS_GPR64:
            o.kind = OpKind::Gpr;
            o.reg = static_cast<uint8_t>(id);
            return true;
        case ZYDIS_REGCLASS_XMM:
        case ZYDIS_REGCLASS_YMM:
            if (id > 15) return false;
            o.kind = OpKind::Vec;
            o.reg = static_cast<uint8_t>(id);
            return true;
        default: return false;
    }
}

uint8_t addressRegister(ZydisRegister r, bool& addr32, bool& ok) {
    if (r == ZYDIS_REGISTER_NONE) return kNoReg;
    const ZydisRegisterClass cls = ZydisRegisterGetClass(r);
    if (cls == ZYDIS_REGCLASS_GPR64 || cls == ZYDIS_REGCLASS_GPR32) {
        if (cls == ZYDIS_REGCLASS_GPR32) addr32 = true;
        return static_cast<uint8_t>(ZydisRegisterGetId(r));
    }
    ok = false;
    return kNoReg;
}

Insn convert(const ZydisDecodedInstruction& d, const ZydisDecodedOperand* ops, uint64_t address) {
    Insn in;
    in.address = address;
    in.length = d.length;
    in.next = address + d.length;
    in.mnemonic = d.mnemonic;
    in.opWidth = static_cast<uint8_t>(d.operand_width / 8);
    in.cond = conditionOf(d.mnemonic);
    if (in.cond >= 0) in.condKind = ZydisMnemonicGetString(d.mnemonic)[0];
    in.count = d.operand_count_visible;
    auto reject = [&](std::string why) {
        in.status = Status::Unsupported;
        in.note = std::move(why);
        return in;
    };
    if (d.attributes & (ZYDIS_ATTRIB_HAS_EVEX | ZYDIS_ATTRIB_HAS_MVEX)) return reject("encodage EVEX/MVEX (AVX-512)");
    if (d.attributes & ZYDIS_ATTRIB_HAS_XOP) return reject("encodage XOP");
    if (!isSupported(d.mnemonic)) return reject("instruction hors du sous-ensemble implemente");
    if (isVectorMnemonic(d.mnemonic) && !(d.attributes & ZYDIS_ATTRIB_HAS_VEX)) return reject("encodage non VEX");
    if (d.attributes & ZYDIS_ATTRIB_HAS_VEX) in.vlen = static_cast<uint8_t>(d.avx.vector_length / 8);
    if (in.count > 4) return reject("trop d'operandes");
    in.locked = (d.attributes & ZYDIS_ATTRIB_HAS_LOCK) != 0;

    for (uint8_t i = 0; i < in.count; ++i) {
        const ZydisDecodedOperand& z = ops[i];
        Operand& o = in.op[i];
        o.size = static_cast<uint8_t>(z.size / 8);
        switch (z.type) {
            case ZYDIS_OPERAND_TYPE_REGISTER:
                if (!convertRegister(z.reg.value, o)) {
                    return reject(std::format("registre {} non pris en charge", ZydisRegisterGetString(z.reg.value)));
                }
                break;
            case ZYDIS_OPERAND_TYPE_MEMORY: {
                if (z.mem.type == ZYDIS_MEMOP_TYPE_VSIB || z.mem.type == ZYDIS_MEMOP_TYPE_MIB) {
                    return reject("adressage VSIB/MIB");
                }
                o.kind = OpKind::Mem;
                if (z.mem.segment == ZYDIS_REGISTER_FS) o.segment = 1;
                if (z.mem.segment == ZYDIS_REGISTER_GS) o.segment = 2;
                o.disp = static_cast<uint64_t>(z.mem.disp.value);
                bool ok = true;
                if (z.mem.base == ZYDIS_REGISTER_RIP) {
                    o.disp += in.next;  // folded: RIP-relative becomes absolute
                } else if (z.mem.base == ZYDIS_REGISTER_EIP) {
                    return reject("adressage relatif a EIP");
                } else {
                    o.base = addressRegister(z.mem.base, o.addr32, ok);
                }
                o.index = addressRegister(z.mem.index, o.addr32, ok);
                o.scale = z.mem.scale;
                if (!ok) return reject("registre d'adresse non pris en charge");
                break;
            }
            case ZYDIS_OPERAND_TYPE_IMMEDIATE:
                o.kind = OpKind::Imm;
                o.imm = z.imm.is_signed ? static_cast<uint64_t>(z.imm.value.s) : z.imm.value.u;
                if (z.imm.is_relative) o.imm = in.next + static_cast<uint64_t>(z.imm.value.s);
                break;
            default: return reject("operande de type pointeur (saut lointain)");
        }
    }
    // xchg with a memory operand is atomic even without the lock prefix.
    if (in.mnemonic == ZYDIS_MNEMONIC_XCHG && (in.op[0].kind == OpKind::Mem || in.op[1].kind == OpKind::Mem)) {
        in.locked = true;
    }
    return in;
}

template <typename T>
T lane(const VectorRegister& v, unsigned i) {
    T x;
    std::memcpy(&x, v.bytes.data() + i * sizeof(T), sizeof(T));
    return x;
}
template <typename T>
void setLane(VectorRegister& v, unsigned i, T x) {
    std::memcpy(v.bytes.data() + i * sizeof(T), &x, sizeof(T));
}

// x86 "integer indefinite" for out-of-range or NaN conversions.
template <typename I, typename F>
I truncateToInt(F x) {
    if (std::isnan(x)) return std::numeric_limits<I>::min();
    const double t = std::trunc(static_cast<double>(x));
    if (t < static_cast<double>(std::numeric_limits<I>::min()) ||
        t >= -static_cast<double>(std::numeric_limits<I>::min())) {
        return std::numeric_limits<I>::min();
    }
    return static_cast<I>(t);
}

}  // namespace

// ---------------------------------------------------------------------------
// Engine
// ---------------------------------------------------------------------------
struct X86Interpreter::Engine {
    X86Interpreter& cpu;
    CpuState& s;
    emu::GuestMemory& mem;
    std::unordered_map<uint64_t, Block> cache;
    Block scratch;  // block from writable code pages (never cached)
    bool exitRequested = false;
    bool pauseRequested = false;
    const std::atomic<bool>* interrupt = nullptr;
    std::unique_ptr<jit::Engine> jitEngine;  // null: interpreter only
    unsigned jitThreshold = 2;
    unsigned jitMaxBlock = 64;
    int64_t exitCode = 0;
    std::vector<uint64_t> trace;
    std::size_t traceDepth = 0;
    std::size_t tracePos = 0;

    // Software TLB: guest page -> host pointer + rights, for accesses inside one
    // RAM page. Flushed at each run() (mappings may have changed in between).
    struct TlbEntry {
        uint64_t page = ~0ULL;
        uint8_t* host = nullptr;
        uint8_t perms = 0;
    };
    static constexpr std::size_t kTlbSize = 256;
    std::array<TlbEntry, kTlbSize> tlb{};
    uint64_t tlbGeneration = ~0ULL;  // GuestMemory::generation() the TLB was filled under
    void flushTlb() {
        tlb.fill(TlbEntry{});
        tlbGeneration = ~0ULL;
    }
    uint8_t* hostAccess(uint64_t a, unsigned size, uint8_t need) {
        const uint64_t page = a >> emu::GuestMemory::kPageBits;
        const uint64_t offset = a & (emu::GuestMemory::kPageSize - 1);
        if (offset + size > emu::GuestMemory::kPageSize) return nullptr;  // crosses a page: slow path
        TlbEntry& e = tlb[page & (kTlbSize - 1)];
        if (e.page != page) {
            const uint64_t pageAddress = page << emu::GuestMemory::kPageBits;
            if (pageAddress >= emu::GuestMemory::kAddressSpaceSize) return nullptr;
            uint8_t* host = mem.hostPointer(pageAddress, emu::GuestMemory::kPageSize);
            if (!host) return nullptr;
            e = {page, host, mem.permissionsAt(pageAddress)};
        }
        return (e.perms & need) == need ? e.host + offset : nullptr;
    }

    explicit Engine(X86Interpreter& c) : cpu(c), s(c.state_), mem(c.memory_) {}

    // ---- faults ---------------------------------------------------------------
    [[noreturn]] void memoryFault() { stop(StopReason::Fault, emu::describe(mem.lastFault())); }

    // ---- decoding ---------------------------------------------------------------
    const Block& blockAt(uint64_t address) {
        if (auto it = cache.find(address); it != cache.end()) return it->second;
        Block b;
        bool cacheable = true;
        uint64_t a = address;
        for (int n = 0; n < 64; ++n) {
            uint8_t bytes[15];
            std::size_t got = 0;
            // Only executable bytes are fetched (checked without recording faults).
            while (got < sizeof(bytes) && (mem.permissionsAt(a + got) & emu::perm::Execute) &&
                   mem.peek(a + got, std::span<uint8_t>(bytes + got, 1))) {
                ++got;
            }
            if (got == 0) {
                if (n == 0) {  // fetch fault at the block start: record and report it
                    uint8_t v = 0;
                    mem.read<uint8_t>(a, v, emu::Access::Execute);
                    memoryFault();
                }
                break;  // the next block will report it
            }
            ZydisDecodedInstruction d;
            ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
            const ZyanStatus st = ZydisDecoderDecodeFull(&decoder(), bytes, got, &d, ops);
            Insn in;
            if (ZYAN_SUCCESS(st)) {
                in = convert(d, ops, a);
            } else if (st == ZYDIS_STATUS_NO_MORE_DATA && got < sizeof(bytes)) {
                // The instruction continues into a non-executable or unmapped page.
                if (n == 0) {
                    uint8_t v = 0;
                    mem.read<uint8_t>(a + got, v, emu::Access::Execute);
                    memoryFault();
                }
                break;
            } else {
                in.address = a;
                in.length = 1;
                in.next = a + 1;
                in.status = Status::Invalid;
            }
            for (uint64_t p = a & ~(emu::GuestMemory::kPageSize - 1); p < a + in.length; p += emu::GuestMemory::kPageSize) {
                if (mem.permissionsAt(p) & emu::perm::Write) cacheable = false;
            }
            const bool last = endsBlock(in);
            a = in.next;
            b.insns.push_back(std::move(in));
            if (last) break;
        }
        if (!cacheable) {
            scratch = std::move(b);
            return scratch;
        }
        b.cached = true;
        return cache.emplace(address, std::move(b)).first->second;
    }

    // ---- operands ----------------------------------------------------------------
    uint64_t ea(const Operand& o) const {
        uint64_t a = o.disp;
        if (o.base != kNoReg) a += s.gpr[o.base];
        if (o.index != kNoReg) a += s.gpr[o.index] * o.scale;
        if (o.addr32) a &= 0xFFFFFFFFULL;
        if (o.segment) a += o.segment == 1 ? s.fsBase : s.gsBase;
        return a;
    }

    uint64_t load(uint64_t a, unsigned size) {
        if (const uint8_t* h = hostAccess(a, size, emu::perm::Read)) {
            switch (size) {
                case 1: return *h;
                case 2: { uint16_t x; std::memcpy(&x, h, 2); return x; }
                case 4: { uint32_t x; std::memcpy(&x, h, 4); return x; }
                case 8: { uint64_t x; std::memcpy(&x, h, 8); return x; }
                default: break;
            }
        }
        bool ok = false;
        uint64_t v = 0;
        switch (size) {
            case 1: { uint8_t x = 0; ok = mem.read(a, x); v = x; break; }
            case 2: { uint16_t x = 0; ok = mem.read(a, x); v = x; break; }
            case 4: { uint32_t x = 0; ok = mem.read(a, x); v = x; break; }
            case 8: { uint64_t x = 0; ok = mem.read(a, x); v = x; break; }
            default: unsupported(std::format("acces memoire de {} octets", size));
        }
        if (!ok) memoryFault();
        return v;
    }
    void store(uint64_t a, unsigned size, uint64_t v) {
        if (uint8_t* h = hostAccess(a, size, emu::perm::Write)) {
            switch (size) {
                case 1: *h = static_cast<uint8_t>(v); return;
                case 2: { const auto x = static_cast<uint16_t>(v); std::memcpy(h, &x, 2); return; }
                case 4: { const auto x = static_cast<uint32_t>(v); std::memcpy(h, &x, 4); return; }
                case 8: std::memcpy(h, &v, 8); return;
                default: break;
            }
        }
        bool ok = false;
        switch (size) {
            case 1: ok = mem.write(a, static_cast<uint8_t>(v)); break;
            case 2: ok = mem.write(a, static_cast<uint16_t>(v)); break;
            case 4: ok = mem.write(a, static_cast<uint32_t>(v)); break;
            case 8: ok = mem.write(a, v); break;
            default: unsupported(std::format("acces memoire de {} octets", size));
        }
        if (!ok) memoryFault();
    }

    uint64_t get(const Operand& o) {
        if (o.kind == OpKind::Gpr && o.size == 8) [[likely]] return s.gpr[o.reg];
        return getSlow(o);
    }
    uint64_t getSlow(const Operand& o) {
        switch (o.kind) {
            case OpKind::Gpr: return s.gpr[o.reg] & maskOf(o.size);
            case OpKind::GprHigh8: return (s.gpr[o.reg] >> 8) & 0xFF;
            case OpKind::Mem: return load(ea(o), o.size);
            case OpKind::Imm: return o.imm;  // already sign-extended to 64 bits when signed
            default: unsupported("operande illisible pour cette instruction");
        }
    }
    void set(const Operand& o, uint64_t v) {
        if (o.kind == OpKind::Gpr) [[likely]] {
            if (o.size == 8) {
                s.gpr[o.reg] = v;
                return;
            }
            if (o.size == 4) {
                s.gpr[o.reg] = v & 0xFFFFFFFFULL;
                return;
            }
        }
        setSlow(o, v);
    }
    void setSlow(const Operand& o, uint64_t v) {
        switch (o.kind) {
            case OpKind::Gpr: {
                uint64_t& r = s.gpr[o.reg];
                switch (o.size) {
                    case 8: r = v; break;
                    case 4: r = v & 0xFFFFFFFFULL; break;  // 32-bit writes zero-extend
                    case 2: r = (r & ~0xFFFFULL) | (v & 0xFFFF); break;
                    case 1: r = (r & ~0xFFULL) | (v & 0xFF); break;
                    default: unsupported("taille de registre");
                }
                break;
            }
            case OpKind::GprHigh8: s.gpr[o.reg] = (s.gpr[o.reg] & ~0xFF00ULL) | ((v & 0xFF) << 8); break;
            case OpKind::Mem: store(ea(o), o.size, v); break;
            default: unsupported("destination non modifiable");
        }
    }
    void setStatus(uint64_t f) { s.rflags = (s.rflags & ~flags::Status) | f; }

    bool condition(int cc) const {
        const uint64_t f = s.rflags;
        const bool cf = f & flags::CF, zf = f & flags::ZF, sf = f & flags::SF, of = f & flags::OF, pf = f & flags::PF;
        bool r = false;
        switch (cc >> 1) {
            case 0: r = of; break;
            case 1: r = cf; break;
            case 2: r = zf; break;
            case 3: r = cf || zf; break;
            case 4: r = sf; break;
            case 5: r = pf; break;
            case 6: r = sf != of; break;
            default: r = zf || (sf != of); break;
        }
        return (cc & 1) ? !r : r;
    }

    // ---- stack ------------------------------------------------------------------------
    void push(uint64_t v, unsigned size = 8) {
        const uint64_t sp = s.gpr[reg::RSP] - size;
        store(sp, size, v);
        s.gpr[reg::RSP] = sp;
    }
    uint64_t pop(unsigned size = 8) {
        const uint64_t v = load(s.gpr[reg::RSP], size);
        s.gpr[reg::RSP] += size;
        return v;
    }

    // ---- ALU --------------------------------------------------------------------------
    struct AluResult {
        uint64_t value;
        uint64_t flags;
    };
    static AluResult add(uint64_t a, uint64_t b, uint64_t c, unsigned size) {
        const uint64_t m = maskOf(size);
        a &= m;
        b &= m;
        const uint64_t r = (a + b + c) & m;
        uint64_t f = szp(r, size) | ((a ^ b ^ r) & flags::AF);
        if ((a ^ r) & (b ^ r) & signOf(size)) f |= flags::OF;
        if (r < a || (c && r == a)) f |= flags::CF;
        return {r, f};
    }
    static AluResult sub(uint64_t a, uint64_t b, uint64_t c, unsigned size) {
        const uint64_t m = maskOf(size);
        a &= m;
        b &= m;
        const uint64_t r = (a - b - c) & m;
        uint64_t f = szp(r, size) | ((a ^ b ^ r) & flags::AF);
        if ((a ^ b) & (a ^ r) & signOf(size)) f |= flags::OF;
        if (a < b || (c && a == b)) f |= flags::CF;
        return {r, f};
    }

    void binaryAlu(const Insn& in) {
        const Operand& d = in.op[0];
        const unsigned size = d.size;
        const uint64_t a = get(d);
        const uint64_t b = get(in.op[1]) & maskOf(size);  // immediates arrive sign-extended
        const uint64_t carry = (s.rflags & flags::CF) ? 1 : 0;
        AluResult r{};
        bool write = true;
        switch (in.mnemonic) {
            case ZYDIS_MNEMONIC_ADD: r = add(a, b, 0, size); break;
            case ZYDIS_MNEMONIC_ADC: r = add(a, b, carry, size); break;
            case ZYDIS_MNEMONIC_SUB: r = sub(a, b, 0, size); break;
            case ZYDIS_MNEMONIC_SBB: r = sub(a, b, carry, size); break;
            case ZYDIS_MNEMONIC_CMP: r = sub(a, b, 0, size); write = false; break;
            case ZYDIS_MNEMONIC_AND: r = {a & b, szp(a & b, size)}; break;
            case ZYDIS_MNEMONIC_OR: r = {a | b, szp(a | b, size)}; break;
            case ZYDIS_MNEMONIC_XOR: r = {(a ^ b) & maskOf(size), szp(a ^ b, size)}; break;
            case ZYDIS_MNEMONIC_TEST: r = {a & b, szp(a & b, size)}; write = false; break;
            default: unsupported("operation arithmetique");
        }
        if (write) set(d, r.value);
        setStatus(r.flags);
    }

    void shift(const Insn& in, uint64_t countIn) {
        const Operand& d = in.op[0];
        const unsigned size = d.size, bits = size * 8;
        const unsigned count = static_cast<unsigned>(countIn & (size == 8 ? 63 : 31));
        if (count == 0) {
            // Flags unchanged, but a 32-bit register destination is still
            // written, hence zero-extended (verified against the host CPU).
            if (d.kind == OpKind::Gpr && size == 4) set(d, get(d));
            return;
        }
        const uint64_t m = maskOf(size), sign = signOf(size);
        const uint64_t a = get(d);
        uint64_t r = 0, f = s.rflags & flags::Status;
        bool cf = false, of = false;
        switch (in.mnemonic) {
            case ZYDIS_MNEMONIC_SHL:
                r = count < 64 ? (a << count) & m : 0;
                cf = count <= bits ? ((a >> (bits - count)) & 1) != 0 : false;
                of = ((r & sign) != 0) != cf;
                f = szp(r, size);
                break;
            case ZYDIS_MNEMONIC_SHR:
                r = a >> count;
                cf = ((a >> (count - 1)) & 1) != 0;
                of = (a & sign) != 0;
                f = szp(r, size);
                break;
            case ZYDIS_MNEMONIC_SAR: {
                const int64_t sa = static_cast<int64_t>(sext(a, size));
                r = static_cast<uint64_t>(sa >> std::min(count, 63U)) & m;
                cf = ((sa >> std::min(count - 1, 63U)) & 1) != 0;
                of = false;
                f = szp(r, size);
                break;
            }
            case ZYDIS_MNEMONIC_ROL: {
                const unsigned c = count % bits;
                r = c ? ((a << c) | (a >> (bits - c))) & m : a;
                cf = (r & 1) != 0;
                of = ((r & sign) != 0) != cf;
                f = s.rflags & (flags::PF | flags::AF | flags::ZF | flags::SF);
                break;
            }
            case ZYDIS_MNEMONIC_ROR: {
                const unsigned c = count % bits;
                r = c ? ((a >> c) | (a << (bits - c))) & m : a;
                cf = (r & sign) != 0;
                of = ((r & sign) != 0) != ((r & (sign >> 1)) != 0);
                f = s.rflags & (flags::PF | flags::AF | flags::ZF | flags::SF);
                break;
            }
            default: unsupported("decalage");
        }
        set(d, r);
        if (cf) f |= flags::CF;
        if (of) f |= flags::OF;
        setStatus(f);
    }

    void multiplyOneOperand(const Insn& in, bool isSigned) {
        const unsigned size = in.op[0].size;
        const uint64_t src = get(in.op[0]);
        uint64_t& rax = s.gpr[reg::RAX];
        uint64_t& rdx = s.gpr[reg::RDX];
        bool overflow = false;
        if (size == 8) {
            uint64_t lo = 0;
            const uint64_t hi = isSigned ? mulS128(rax, src, lo) : mulU128(rax, src, lo);
            overflow = isSigned ? hi != static_cast<uint64_t>(static_cast<int64_t>(lo) >> 63) : hi != 0;
            rax = lo;
            rdx = hi;
        } else {
            const unsigned bits = size * 8;
            const uint64_t a = rax & maskOf(size);
            uint64_t full = 0;
            if (isSigned) {
                full = static_cast<uint64_t>(static_cast<int64_t>(sext(a, size)) * static_cast<int64_t>(sext(src, size)));
                overflow = sext(full & maskOf(size), size) != full;
            } else {
                full = a * src;
                overflow = (full >> bits) != 0;
            }
            const uint64_t lo = full & maskOf(size), hi = (full >> bits) & maskOf(size);
            if (size == 1) {
                rax = (rax & ~0xFFFFULL) | (full & 0xFFFF);
            } else if (size == 2) {
                rax = (rax & ~0xFFFFULL) | lo;
                rdx = (rdx & ~0xFFFFULL) | hi;
            } else {
                rax = lo;
                rdx = hi;
            }
        }
        uint64_t f = szp(rax, size == 1 ? 2 : size) & ~flags::AF;
        if (overflow) f |= flags::CF | flags::OF;
        setStatus(f);
    }

    void divide(const Insn& in, bool isSigned) {
        const unsigned size = in.op[0].size;
        const uint64_t divisor = get(in.op[0]);
        if (divisor == 0) stop(StopReason::Fault, "division par zero (#DE)");
        uint64_t& rax = s.gpr[reg::RAX];
        uint64_t& rdx = s.gpr[reg::RDX];
        auto divError = [] { stop(StopReason::Fault, "depassement du quotient (#DE)"); };
        if (size == 8) {
            if (!isSigned) {
                if (rdx >= divisor) divError();
                uint64_t rem = 0;
                const uint64_t q = divU128(rdx, rax, divisor, rem);
                rax = q;
                rdx = rem;
            } else {
                const bool negN = static_cast<int64_t>(rdx) < 0;
                const bool negD = static_cast<int64_t>(divisor) < 0;
                uint64_t hi = rdx, lo = rax;
                if (negN) {
                    lo = ~lo + 1;
                    hi = ~hi + (lo == 0 ? 1 : 0);
                }
                const uint64_t d = negD ? ~divisor + 1 : divisor;
                if (hi >= d) divError();
                uint64_t rem = 0;
                const uint64_t q = divU128(hi, lo, d, rem);
                const bool negQ = negN != negD;
                if ((!negQ && q > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) ||
                    (negQ && q > (1ULL << 63))) {
                    divError();
                }
                rax = negQ ? ~q + 1 : q;
                rdx = negN ? ~rem + 1 : rem;
            }
            return;
        }
        const unsigned bits = size * 8;
        const uint64_t m = maskOf(size);
        const uint64_t dividendLo = rax & m;
        const uint64_t dividendHi = size == 1 ? ((rax >> 8) & 0xFF) : (rdx & m);
        const uint64_t dividend = (dividendHi << bits) | dividendLo;  // at most 64 bits
        uint64_t q = 0, r = 0;
        if (!isSigned) {
            q = dividend / divisor;
            r = dividend % divisor;
            if (q > m) divError();
        } else {
            const int64_t n = static_cast<int64_t>(sext(dividend, size * 2));
            const int64_t dv = static_cast<int64_t>(sext(divisor, size));
            if (n == std::numeric_limits<int64_t>::min() && dv == -1) divError();
            const int64_t sq = n / dv, sr = n % dv;
            if (sq < static_cast<int64_t>(sext(signOf(size), size)) || sq > static_cast<int64_t>(signOf(size) - 1)) {
                divError();
            }
            q = static_cast<uint64_t>(sq) & m;
            r = static_cast<uint64_t>(sr) & m;
        }
        if (size == 1) {
            rax = (rax & ~0xFFFFULL) | (r << 8) | q;
        } else if (size == 2) {
            rax = (rax & ~0xFFFFULL) | q;
            rdx = (rdx & ~0xFFFFULL) | r;
        } else {
            rax = q;
            rdx = r;
        }
    }

    // ---- vectors ----------------------------------------------------------------------
    // VEX vector length in bytes: 16 or 32 (bounded, so every lane loop provably stays inside a register).
    static unsigned width(const Insn& in) { return in.vlen > 16 ? 32U : 16U; }
    VectorRegister readVec(const Operand& o, unsigned bytes, unsigned alignment = 0) {
        if (o.kind == OpKind::Vec) return s.ymm[o.reg];
        if (o.kind != OpKind::Mem) unsupported("operande vectoriel inattendu");
        const uint64_t a = ea(o);
        if (alignment && (a % alignment) != 0) {
            stop(StopReason::Fault,
                 std::format("acces vectoriel aligne a l'adresse non alignee 0x{:X} (#GP, alignement {} octets)", a,
                             alignment));
        }
        VectorRegister v;
        for (unsigned i = 0; i < bytes;) {
            if (bytes - i >= 8) {
                setLane<uint64_t>(v, i / 8, load(a + i, 8));
                i += 8;
            } else {
                v.bytes[i] = static_cast<uint8_t>(load(a + i, 1));
                ++i;
            }
        }
        return v;
    }
    void writeVecMem(uint64_t a, const VectorRegister& v, unsigned bytes) {
        // Check every touched page first: a fault must not leave a partial store.
        for (uint64_t p = a & ~(emu::GuestMemory::kPageSize - 1); p < a + bytes; p += emu::GuestMemory::kPageSize) {
            if (!(mem.permissionsAt(p) & emu::perm::Write)) {
                const uint64_t at = std::max(a, p);
                mem.write<uint8_t>(at, 0);  // fails without side effect and records the fault
                memoryFault();
            }
        }
        for (unsigned i = 0; i < bytes; i += 8) {
            if (bytes - i >= 8) {
                store(a + i, 8, lane<uint64_t>(v, i / 8));
            } else {
                for (unsigned k = i; k < bytes; ++k) store(a + k, 1, v.bytes[k]);
            }
        }
    }
    // VEX semantics: bits above `bytes` are zeroed.
    void writeVecReg(unsigned r, VectorRegister v, unsigned bytes) {
        std::fill(v.bytes.begin() + bytes, v.bytes.end(), uint8_t{0});
        s.ymm[r] = v;
    }
    void writeVec(const Operand& o, const VectorRegister& v, unsigned bytes, unsigned alignment = 0) {
        if (o.kind == OpKind::Vec) {
            writeVecReg(o.reg, v, bytes);
        } else if (o.kind == OpKind::Mem) {
            const uint64_t a = ea(o);
            if (alignment && (a % alignment) != 0) {
                stop(StopReason::Fault,
                     std::format("acces vectoriel aligne a l'adresse non alignee 0x{:X} (#GP, alignement {} octets)",
                                 a, alignment));
            }
            writeVecMem(a, v, bytes);
        } else {
            unsupported("destination vectorielle inattendue");
        }
    }

    template <typename T, typename F>
    void lanes(const Insn& in, F f) {
        const unsigned n = width(in);
        const VectorRegister a = readVec(in.op[1], n);
        const VectorRegister b = readVec(in.op[2], n);
        VectorRegister r;
        for (unsigned i = 0; i < n / sizeof(T); ++i) setLane<T>(r, i, f(lane<T>(a, i), lane<T>(b, i)));
        writeVecReg(in.op[0].reg, r, n);
    }
    template <typename T, typename F>
    void scalar(const Insn& in, F f) {
        const VectorRegister a = readVec(in.op[1], 16);
        const VectorRegister b = readVec(in.op[2], sizeof(T));
        VectorRegister r = a;
        setLane<T>(r, 0, f(lane<T>(a, 0), lane<T>(b, 0)));
        writeVecReg(in.op[0].reg, r, 16);
    }
    // FMA: order 132 = d*c + b, 213 = b*d + c, 231 = b*c + d (d = destination).
    template <typename T>
    void fma(const Insn& in, int order, bool packed) {
        const unsigned n = packed ? width(in) : 16;
        const VectorRegister d = s.ymm[in.op[0].reg];
        const VectorRegister b = readVec(in.op[1], n);
        const VectorRegister c = readVec(in.op[2], packed ? n : static_cast<unsigned>(sizeof(T)));
        VectorRegister r = d;
        const unsigned count = packed ? n / static_cast<unsigned>(sizeof(T)) : 1;
        for (unsigned i = 0; i < count; ++i) {
            const T x = lane<T>(d, i), y = lane<T>(b, i), z = lane<T>(c, i);
            T v{};
            if (order == 132) v = std::fma(x, z, y);
            else if (order == 213) v = std::fma(y, x, z);
            else v = std::fma(y, z, x);
            setLane<T>(r, i, v);
        }
        writeVecReg(in.op[0].reg, r, n);
    }
    // Packed shifts: immediate count, or count in the low 64 bits of an xmm/m128.
    template <typename T>
    void packedShift(const Insn& in, int kind /* 0 = left, 1 = logical right, 2 = arithmetic right */) {
        const unsigned n = width(in), bits = sizeof(T) * 8;
        const VectorRegister a = readVec(in.op[1], n);
        const uint64_t count = in.op[2].kind == OpKind::Imm ? (in.op[2].imm & 0xFF)
                                                             : lane<uint64_t>(readVec(in.op[2], 16), 0);
        VectorRegister r;
        for (unsigned i = 0; i < n / sizeof(T); ++i) {
            const T v = lane<T>(a, i);
            T out{};
            if (kind == 2) {
                using S = std::make_signed_t<T>;
                const unsigned c = count >= bits ? bits - 1 : static_cast<unsigned>(count);
                out = static_cast<T>(static_cast<S>(v) >> c);
            } else if (count < bits) {
                out = kind == 0 ? static_cast<T>(v << count) : static_cast<T>(v >> count);
            }
            setLane<T>(r, i, out);
        }
        writeVecReg(in.op[0].reg, r, n);
    }
    // vpmovzx / vpmovsx: widen the low elements of the source.
    template <typename From, typename To>
    void widen(const Insn& in) {
        const unsigned n = width(in), count = n / static_cast<unsigned>(sizeof(To));
        const VectorRegister a = readVec(in.op[1], count * static_cast<unsigned>(sizeof(From)));
        VectorRegister r;
        for (unsigned i = 0; i < count; ++i) setLane<To>(r, i, static_cast<To>(lane<From>(a, i)));
        writeVecReg(in.op[0].reg, r, n);
    }

    void broadcast(const Insn& in, unsigned element) {
        const VectorRegister src = readVec(in.op[1], element);
        VectorRegister r;
        for (unsigned i = 0; i < width(in); i += element) std::memcpy(r.bytes.data() + i, src.bytes.data(), element);
        writeVecReg(in.op[0].reg, r, width(in));
    }
    template <typename T>
    void compareScalar(const Insn& in) {
        const T a = lane<T>(readVec(in.op[0], sizeof(T)), 0);
        const T b = lane<T>(readVec(in.op[1], sizeof(T)), 0);
        uint64_t f = 0;
        if (std::isnan(a) || std::isnan(b)) f = flags::ZF | flags::PF | flags::CF;
        else if (a < b) f = flags::CF;
        else if (a == b) f = flags::ZF;
        setStatus(f);
    }

    void execVector(const Insn& in) {
        const unsigned n = width(in);
        const Operand& d = in.op[0];
        switch (in.mnemonic) {
            case ZYDIS_MNEMONIC_VMOVAPS: case ZYDIS_MNEMONIC_VMOVAPD: case ZYDIS_MNEMONIC_VMOVDQA:
                writeVec(d, readVec(in.op[1], n, n), n, n);
                return;
            case ZYDIS_MNEMONIC_VMOVUPS: case ZYDIS_MNEMONIC_VMOVUPD: case ZYDIS_MNEMONIC_VMOVDQU:
                writeVec(d, readVec(in.op[1], n), n);
                return;
            case ZYDIS_MNEMONIC_VMOVSS: case ZYDIS_MNEMONIC_VMOVSD: {
                const unsigned e = in.mnemonic == ZYDIS_MNEMONIC_VMOVSS ? 4 : 8;
                if (in.count == 3) {  // reg, reg, reg: merge
                    VectorRegister r = s.ymm[in.op[1].reg];
                    std::memcpy(r.bytes.data(), s.ymm[in.op[2].reg].bytes.data(), e);
                    writeVecReg(d.reg, r, 16);
                } else if (d.kind == OpKind::Mem) {
                    writeVecMem(ea(d), s.ymm[in.op[1].reg], e);
                } else {
                    writeVecReg(d.reg, readVec(in.op[1], e), e);  // load: zero the rest
                }
                return;
            }
            case ZYDIS_MNEMONIC_VMOVD: case ZYDIS_MNEMONIC_VMOVQ: {
                const unsigned e = in.mnemonic == ZYDIS_MNEMONIC_VMOVD ? 4 : 8;
                const Operand& src = in.op[1];
                if (d.kind == OpKind::Vec) {
                    VectorRegister r;
                    if (src.kind == OpKind::Vec) {
                        std::memcpy(r.bytes.data(), s.ymm[src.reg].bytes.data(), e);
                    } else {
                        const uint64_t v = get(src);
                        std::memcpy(r.bytes.data(), &v, e);
                    }
                    writeVecReg(d.reg, r, 16);
                } else {
                    uint64_t v = 0;
                    std::memcpy(&v, s.ymm[src.reg].bytes.data(), e);
                    set(d, v);
                }
                return;
            }
            case ZYDIS_MNEMONIC_VZEROUPPER:
                for (auto& r : s.ymm) std::fill(r.bytes.begin() + 16, r.bytes.end(), uint8_t{0});
                return;
            case ZYDIS_MNEMONIC_VZEROALL:
                for (auto& r : s.ymm) r = VectorRegister{};
                return;
            case ZYDIS_MNEMONIC_VPXOR: case ZYDIS_MNEMONIC_VXORPS: case ZYDIS_MNEMONIC_VXORPD:
                lanes<uint64_t>(in, [](uint64_t a, uint64_t b) { return a ^ b; });
                return;
            case ZYDIS_MNEMONIC_VPAND: case ZYDIS_MNEMONIC_VANDPS: case ZYDIS_MNEMONIC_VANDPD:
                lanes<uint64_t>(in, [](uint64_t a, uint64_t b) { return a & b; });
                return;
            case ZYDIS_MNEMONIC_VPANDN: case ZYDIS_MNEMONIC_VANDNPS: case ZYDIS_MNEMONIC_VANDNPD:
                lanes<uint64_t>(in, [](uint64_t a, uint64_t b) { return ~a & b; });
                return;
            case ZYDIS_MNEMONIC_VPOR: case ZYDIS_MNEMONIC_VORPS: case ZYDIS_MNEMONIC_VORPD:
                lanes<uint64_t>(in, [](uint64_t a, uint64_t b) { return a | b; });
                return;
            case ZYDIS_MNEMONIC_VPADDB: lanes<uint8_t>(in, [](uint8_t a, uint8_t b) { return static_cast<uint8_t>(a + b); }); return;
            case ZYDIS_MNEMONIC_VPADDW: lanes<uint16_t>(in, [](uint16_t a, uint16_t b) { return static_cast<uint16_t>(a + b); }); return;
            case ZYDIS_MNEMONIC_VPADDD: lanes<uint32_t>(in, [](uint32_t a, uint32_t b) { return a + b; }); return;
            case ZYDIS_MNEMONIC_VPADDQ: lanes<uint64_t>(in, [](uint64_t a, uint64_t b) { return a + b; }); return;
            case ZYDIS_MNEMONIC_VPSUBB: lanes<uint8_t>(in, [](uint8_t a, uint8_t b) { return static_cast<uint8_t>(a - b); }); return;
            case ZYDIS_MNEMONIC_VPSUBW: lanes<uint16_t>(in, [](uint16_t a, uint16_t b) { return static_cast<uint16_t>(a - b); }); return;
            case ZYDIS_MNEMONIC_VPSUBD: lanes<uint32_t>(in, [](uint32_t a, uint32_t b) { return a - b; }); return;
            case ZYDIS_MNEMONIC_VPSUBQ: lanes<uint64_t>(in, [](uint64_t a, uint64_t b) { return a - b; }); return;
            case ZYDIS_MNEMONIC_VADDPS: lanes<float>(in, [](float a, float b) { return a + b; }); return;
            case ZYDIS_MNEMONIC_VSUBPS: lanes<float>(in, [](float a, float b) { return a - b; }); return;
            case ZYDIS_MNEMONIC_VMULPS: lanes<float>(in, [](float a, float b) { return a * b; }); return;
            case ZYDIS_MNEMONIC_VDIVPS: lanes<float>(in, [](float a, float b) { return a / b; }); return;
            case ZYDIS_MNEMONIC_VADDPD: lanes<double>(in, [](double a, double b) { return a + b; }); return;
            case ZYDIS_MNEMONIC_VSUBPD: lanes<double>(in, [](double a, double b) { return a - b; }); return;
            case ZYDIS_MNEMONIC_VMULPD: lanes<double>(in, [](double a, double b) { return a * b; }); return;
            case ZYDIS_MNEMONIC_VDIVPD: lanes<double>(in, [](double a, double b) { return a / b; }); return;
            case ZYDIS_MNEMONIC_VADDSS: scalar<float>(in, [](float a, float b) { return a + b; }); return;
            case ZYDIS_MNEMONIC_VSUBSS: scalar<float>(in, [](float a, float b) { return a - b; }); return;
            case ZYDIS_MNEMONIC_VMULSS: scalar<float>(in, [](float a, float b) { return a * b; }); return;
            case ZYDIS_MNEMONIC_VDIVSS: scalar<float>(in, [](float a, float b) { return a / b; }); return;
            case ZYDIS_MNEMONIC_VADDSD: scalar<double>(in, [](double a, double b) { return a + b; }); return;
            case ZYDIS_MNEMONIC_VSUBSD: scalar<double>(in, [](double a, double b) { return a - b; }); return;
            case ZYDIS_MNEMONIC_VMULSD: scalar<double>(in, [](double a, double b) { return a * b; }); return;
            case ZYDIS_MNEMONIC_VDIVSD: scalar<double>(in, [](double a, double b) { return a / b; }); return;
            case ZYDIS_MNEMONIC_VFMADD132PS: fma<float>(in, 132, true); return;
            case ZYDIS_MNEMONIC_VFMADD213PS: fma<float>(in, 213, true); return;
            case ZYDIS_MNEMONIC_VFMADD231PS: fma<float>(in, 231, true); return;
            case ZYDIS_MNEMONIC_VFMADD132PD: fma<double>(in, 132, true); return;
            case ZYDIS_MNEMONIC_VFMADD213PD: fma<double>(in, 213, true); return;
            case ZYDIS_MNEMONIC_VFMADD231PD: fma<double>(in, 231, true); return;
            case ZYDIS_MNEMONIC_VFMADD132SS: fma<float>(in, 132, false); return;
            case ZYDIS_MNEMONIC_VFMADD213SS: fma<float>(in, 213, false); return;
            case ZYDIS_MNEMONIC_VFMADD231SS: fma<float>(in, 231, false); return;
            case ZYDIS_MNEMONIC_VFMADD132SD: fma<double>(in, 132, false); return;
            case ZYDIS_MNEMONIC_VFMADD213SD: fma<double>(in, 213, false); return;
            case ZYDIS_MNEMONIC_VFMADD231SD: fma<double>(in, 231, false); return;
            case ZYDIS_MNEMONIC_VBROADCASTSS: case ZYDIS_MNEMONIC_VPBROADCASTD: broadcast(in, 4); return;
            case ZYDIS_MNEMONIC_VBROADCASTSD: case ZYDIS_MNEMONIC_VPBROADCASTQ: broadcast(in, 8); return;
            case ZYDIS_MNEMONIC_VPBROADCASTB: broadcast(in, 1); return;
            case ZYDIS_MNEMONIC_VPBROADCASTW: broadcast(in, 2); return;
            case ZYDIS_MNEMONIC_VSHUFPS: {
                const VectorRegister a = readVec(in.op[1], n), b = readVec(in.op[2], n);
                const uint64_t imm = in.op[3].imm;
                VectorRegister r;
                for (unsigned base = 0; base < n / 4; base += 4) {
                    setLane<uint32_t>(r, base + 0, lane<uint32_t>(a, base + static_cast<unsigned>(imm & 3)));
                    setLane<uint32_t>(r, base + 1, lane<uint32_t>(a, base + static_cast<unsigned>((imm >> 2) & 3)));
                    setLane<uint32_t>(r, base + 2, lane<uint32_t>(b, base + static_cast<unsigned>((imm >> 4) & 3)));
                    setLane<uint32_t>(r, base + 3, lane<uint32_t>(b, base + static_cast<unsigned>((imm >> 6) & 3)));
                }
                writeVecReg(d.reg, r, n);
                return;
            }
            case ZYDIS_MNEMONIC_VSHUFPD: {
                const VectorRegister a = readVec(in.op[1], n), b = readVec(in.op[2], n);
                const uint64_t imm = in.op[3].imm;
                VectorRegister r;
                for (unsigned i = 0; i < n / 8; i += 2) {
                    setLane<uint64_t>(r, i, lane<uint64_t>(a, i + static_cast<unsigned>((imm >> i) & 1)));
                    setLane<uint64_t>(r, i + 1, lane<uint64_t>(b, i + static_cast<unsigned>((imm >> (i + 1)) & 1)));
                }
                writeVecReg(d.reg, r, n);
                return;
            }
            case ZYDIS_MNEMONIC_VPSHUFD: {
                const VectorRegister a = readVec(in.op[1], n);
                const uint64_t imm = in.op[2].imm;
                VectorRegister r;
                for (unsigned base = 0; base < n / 4; base += 4) {
                    for (unsigned i = 0; i < 4; ++i) {
                        setLane<uint32_t>(r, base + i, lane<uint32_t>(a, base + static_cast<unsigned>((imm >> (2 * i)) & 3)));
                    }
                }
                writeVecReg(d.reg, r, n);
                return;
            }
            case ZYDIS_MNEMONIC_VMOVSHDUP: case ZYDIS_MNEMONIC_VMOVSLDUP: {
                const VectorRegister a = readVec(in.op[1], n);
                const unsigned pick = in.mnemonic == ZYDIS_MNEMONIC_VMOVSHDUP ? 1 : 0;
                VectorRegister r;
                for (unsigned i = 0; i < n / 4; i += 2) {
                    const uint32_t v = lane<uint32_t>(a, i + pick);
                    setLane<uint32_t>(r, i, v);
                    setLane<uint32_t>(r, i + 1, v);
                }
                writeVecReg(d.reg, r, n);
                return;
            }
            case ZYDIS_MNEMONIC_VEXTRACTF128: case ZYDIS_MNEMONIC_VEXTRACTI128: {
                const VectorRegister a = s.ymm[in.op[1].reg];
                VectorRegister r;
                std::memcpy(r.bytes.data(), a.bytes.data() + 16 * (in.op[2].imm & 1), 16);
                writeVec(d, r, 16);
                return;
            }
            case ZYDIS_MNEMONIC_VINSERTF128: case ZYDIS_MNEMONIC_VINSERTI128: {
                VectorRegister r = s.ymm[in.op[1].reg];
                const VectorRegister b = readVec(in.op[2], 16);
                std::memcpy(r.bytes.data() + 16 * (in.op[3].imm & 1), b.bytes.data(), 16);
                writeVecReg(d.reg, r, 32);
                return;
            }
            case ZYDIS_MNEMONIC_VCVTTSS2SI: {
                const float x = lane<float>(readVec(in.op[1], 4), 0);
                set(d, d.size == 8 ? static_cast<uint64_t>(truncateToInt<int64_t>(x))
                                   : static_cast<uint32_t>(truncateToInt<int32_t>(x)));
                return;
            }
            case ZYDIS_MNEMONIC_VCVTTSD2SI: {
                const double x = lane<double>(readVec(in.op[1], 8), 0);
                set(d, d.size == 8 ? static_cast<uint64_t>(truncateToInt<int64_t>(x))
                                   : static_cast<uint32_t>(truncateToInt<int32_t>(x)));
                return;
            }
            case ZYDIS_MNEMONIC_VCVTSI2SS: case ZYDIS_MNEMONIC_VCVTSI2SD: {
                VectorRegister r = s.ymm[in.op[1].reg];
                const uint64_t raw = get(in.op[2]);
                const int64_t v = static_cast<int64_t>(sext(raw, in.op[2].size));
                if (in.mnemonic == ZYDIS_MNEMONIC_VCVTSI2SS) setLane<float>(r, 0, static_cast<float>(v));
                else setLane<double>(r, 0, static_cast<double>(v));
                writeVecReg(d.reg, r, 16);
                return;
            }
            case ZYDIS_MNEMONIC_VPMULLW:
                lanes<uint16_t>(in, [](uint16_t a, uint16_t b) { return static_cast<uint16_t>(uint32_t{a} * b); });
                return;
            case ZYDIS_MNEMONIC_VPMULHUW:
                lanes<uint16_t>(in, [](uint16_t a, uint16_t b) { return static_cast<uint16_t>((uint32_t{a} * b) >> 16); });
                return;
            case ZYDIS_MNEMONIC_VPMULHW:
                lanes<uint16_t>(in, [](uint16_t a, uint16_t b) {
                    const int32_t p = int32_t{static_cast<int16_t>(a)} * int32_t{static_cast<int16_t>(b)};
                    return static_cast<uint16_t>(static_cast<uint32_t>(p) >> 16);
                });
                return;
            case ZYDIS_MNEMONIC_VPMULLD:
                lanes<uint32_t>(in, [](uint32_t a, uint32_t b) { return static_cast<uint32_t>(uint64_t{a} * b); });
                return;
            case ZYDIS_MNEMONIC_VPSLLW: packedShift<uint16_t>(in, 0); return;
            case ZYDIS_MNEMONIC_VPSLLD: packedShift<uint32_t>(in, 0); return;
            case ZYDIS_MNEMONIC_VPSLLQ: packedShift<uint64_t>(in, 0); return;
            case ZYDIS_MNEMONIC_VPSRLW: packedShift<uint16_t>(in, 1); return;
            case ZYDIS_MNEMONIC_VPSRLD: packedShift<uint32_t>(in, 1); return;
            case ZYDIS_MNEMONIC_VPSRLQ: packedShift<uint64_t>(in, 1); return;
            case ZYDIS_MNEMONIC_VPSRAW: packedShift<uint16_t>(in, 2); return;
            case ZYDIS_MNEMONIC_VPSRAD: packedShift<uint32_t>(in, 2); return;
            case ZYDIS_MNEMONIC_VPMOVZXBW: widen<uint8_t, uint16_t>(in); return;
            case ZYDIS_MNEMONIC_VPMOVZXBD: widen<uint8_t, uint32_t>(in); return;
            case ZYDIS_MNEMONIC_VPMOVZXBQ: widen<uint8_t, uint64_t>(in); return;
            case ZYDIS_MNEMONIC_VPMOVZXWD: widen<uint16_t, uint32_t>(in); return;
            case ZYDIS_MNEMONIC_VPMOVZXWQ: widen<uint16_t, uint64_t>(in); return;
            case ZYDIS_MNEMONIC_VPMOVZXDQ: widen<uint32_t, uint64_t>(in); return;
            case ZYDIS_MNEMONIC_VPMOVSXBW: widen<int8_t, int16_t>(in); return;
            case ZYDIS_MNEMONIC_VPMOVSXBD: widen<int8_t, int32_t>(in); return;
            case ZYDIS_MNEMONIC_VPMOVSXBQ: widen<int8_t, int64_t>(in); return;
            case ZYDIS_MNEMONIC_VPMOVSXWD: widen<int16_t, int32_t>(in); return;
            case ZYDIS_MNEMONIC_VPMOVSXWQ: widen<int16_t, int64_t>(in); return;
            case ZYDIS_MNEMONIC_VPMOVSXDQ: widen<int32_t, int64_t>(in); return;
            case ZYDIS_MNEMONIC_VCVTDQ2PS: {
                const VectorRegister a = readVec(in.op[1], n);
                VectorRegister r;
                for (unsigned i = 0; i < n / 4; ++i) setLane<float>(r, i, static_cast<float>(lane<int32_t>(a, i)));
                writeVecReg(d.reg, r, n);
                return;
            }
            case ZYDIS_MNEMONIC_VCVTTPS2DQ: {
                const VectorRegister a = readVec(in.op[1], n);
                VectorRegister r;
                for (unsigned i = 0; i < n / 4; ++i) setLane<int32_t>(r, i, truncateToInt<int32_t>(lane<float>(a, i)));
                writeVecReg(d.reg, r, n);
                return;
            }
            case ZYDIS_MNEMONIC_VPUNPCKLQDQ: {  // per 128-bit lane: low quadword of src1, then of src2
                const VectorRegister a = readVec(in.op[1], n), b = readVec(in.op[2], n);
                VectorRegister r;
                for (unsigned lane128 = 0; lane128 < n / 16; ++lane128) {
                    setLane<uint64_t>(r, lane128 * 2, lane<uint64_t>(a, lane128 * 2));
                    setLane<uint64_t>(r, lane128 * 2 + 1, lane<uint64_t>(b, lane128 * 2));
                }
                writeVecReg(d.reg, r, n);
                return;
            }
            case ZYDIS_MNEMONIC_VPCMPEQD:
                lanes<uint32_t>(in, [](uint32_t a, uint32_t b) { return a == b ? 0xFFFFFFFFU : 0U; });
                return;
            case ZYDIS_MNEMONIC_VPCMPEQQ:
                lanes<uint64_t>(in, [](uint64_t a, uint64_t b) { return a == b ? ~0ULL : 0ULL; });
                return;
            case ZYDIS_MNEMONIC_VPMULUDQ:  // low unsigned dword of each quadword, 64-bit products
                lanes<uint64_t>(in, [](uint64_t a, uint64_t b) { return (a & 0xFFFFFFFFULL) * (b & 0xFFFFFFFFULL); });
                return;
            case ZYDIS_MNEMONIC_VPCMPGTQ:
                lanes<uint64_t>(in, [](uint64_t a, uint64_t b) {
                    return static_cast<int64_t>(a) > static_cast<int64_t>(b) ? ~0ULL : 0ULL;
                });
                return;
            case ZYDIS_MNEMONIC_VPERMQ: {  // ymm only: quadword i <- quadword imm[2i+1:2i]
                const VectorRegister a = readVec(in.op[1], 32);
                const uint64_t imm = in.op[2].imm;
                VectorRegister r;
                for (unsigned i = 0; i < 4; ++i) setLane<uint64_t>(r, i, lane<uint64_t>(a, static_cast<unsigned>((imm >> (2 * i)) & 3)));
                writeVecReg(d.reg, r, 32);
                return;
            }
            case ZYDIS_MNEMONIC_VPBLENDD: {  // dword i from src2 when bit i of imm is set
                const VectorRegister a = readVec(in.op[1], n), b = readVec(in.op[2], n);
                const uint64_t imm = in.op[3].imm;
                VectorRegister r;
                for (unsigned i = 0; i < n / 4; ++i) setLane<uint32_t>(r, i, lane<uint32_t>((imm >> i) & 1 ? b : a, i));
                writeVecReg(d.reg, r, n);
                return;
            }
            case ZYDIS_MNEMONIC_VBLENDVPS: {  // dword i from src2 when the sign bit of mask dword i is set
                const VectorRegister a = readVec(in.op[1], n), b = readVec(in.op[2], n), m = readVec(in.op[3], n);
                VectorRegister r;
                for (unsigned i = 0; i < n / 4; ++i) setLane<uint32_t>(r, i, lane<uint32_t>(lane<uint32_t>(m, i) >> 31 ? b : a, i));
                writeVecReg(d.reg, r, n);
                return;
            }
            case ZYDIS_MNEMONIC_VCVTDQ2PD: {  // n/8 signed dwords (low half of the source) -> doubles
                const VectorRegister a = readVec(in.op[1], n / 2);
                VectorRegister r;
                for (unsigned i = 0; i < n / 8; ++i) setLane<double>(r, i, static_cast<double>(lane<int32_t>(a, i)));
                writeVecReg(d.reg, r, n);
                return;
            }
            case ZYDIS_MNEMONIC_VPACKSSDW: {  // per 128-bit lane: 4 dwords of src1 then of src2, signed saturation
                const VectorRegister a = readVec(in.op[1], n), b = readVec(in.op[2], n);
                auto sat = [](int32_t v) { return static_cast<int16_t>(std::clamp<int32_t>(v, INT16_MIN, INT16_MAX)); };
                VectorRegister r;
                for (unsigned l = 0; l < n / 16; ++l) {
                    for (unsigned i = 0; i < 4; ++i) {
                        setLane<int16_t>(r, l * 8 + i, sat(lane<int32_t>(a, l * 4 + i)));
                        setLane<int16_t>(r, l * 8 + 4 + i, sat(lane<int32_t>(b, l * 4 + i)));
                    }
                }
                writeVecReg(d.reg, r, n);
                return;
            }
            case ZYDIS_MNEMONIC_VPEXTRD:  // r32 / m32 <- dword imm[1:0] of the xmm source
                set(d, lane<uint32_t>(s.ymm[in.op[1].reg], static_cast<unsigned>(in.op[2].imm & 3)));
                return;
            case ZYDIS_MNEMONIC_VUCOMISS: case ZYDIS_MNEMONIC_VCOMISS: compareScalar<float>(in); return;
            case ZYDIS_MNEMONIC_VUCOMISD: case ZYDIS_MNEMONIC_VCOMISD: compareScalar<double>(in); return;
            default: unsupported("instruction vectorielle");
        }
    }

    // ---- atomic read-modify-write ---------------------------------------------------------------
    // Host pointer to the (naturally aligned) memory operand of a locked
    // instruction, with read and write rights; faults exactly like the
    // equivalent load + store otherwise.
    uint8_t* lockedTarget(const Operand& d) {
        if (d.kind != OpKind::Mem) unsupported("verrouillage sans operande memoire");
        const uint64_t a = ea(d);
        if (a % d.size) unsupported(std::format("operation verrouillee non alignee a 0x{:X} (split lock)", a));
        uint8_t* h = hostAccess(a, d.size, emu::perm::Read | emu::perm::Write);
        if (!h) {
            store(a, d.size, load(a, d.size));  // raises the fault
            unsupported("operation verrouillee hors de la RAM invitee");
        }
        return h;
    }
    // Atomically replaces the value v by f(v); returns v.
    template <typename T, typename F>
    static uint64_t casLoop(uint8_t* h, F&& f) {
        std::atomic_ref<T> ref(*reinterpret_cast<T*>(h));
        T old = ref.load();
        while (!ref.compare_exchange_weak(old, static_cast<T>(f(uint64_t{old})))) {
        }
        return old;
    }
    template <typename F>
    uint64_t atomicUpdate(const Operand& d, F&& f) {
        uint8_t* h = lockedTarget(d);
        switch (d.size) {
            case 1: return casLoop<uint8_t>(h, f);
            case 2: return casLoop<uint16_t>(h, f);
            case 4: return casLoop<uint32_t>(h, f);
            case 8: return casLoop<uint64_t>(h, f);
            default: unsupported("taille d'operation verrouillee");
        }
    }
    // Single hardware read-modify-write (lock xadd / lock and ... / xchg on the host):
    // no compare-and-swap retry storm under contention (measured, see docs/x86-performance.md).
    enum class FetchOp : uint8_t { Add, And, Or, Xor, Exchange };
    template <typename T>
    static uint64_t fetchOp(uint8_t* h, FetchOp op, uint64_t value) {
        std::atomic_ref<T> ref(*reinterpret_cast<T*>(h));
        const T v = static_cast<T>(value);
        switch (op) {
            case FetchOp::Add: return ref.fetch_add(v);
            case FetchOp::And: return ref.fetch_and(v);
            case FetchOp::Or: return ref.fetch_or(v);
            case FetchOp::Xor: return ref.fetch_xor(v);
            default: return ref.exchange(v);
        }
    }
    uint64_t atomicFetch(const Operand& d, FetchOp op, uint64_t value) {
        uint8_t* h = lockedTarget(d);
        switch (d.size) {
            case 1: return fetchOp<uint8_t>(h, op, value);
            case 2: return fetchOp<uint16_t>(h, op, value);
            case 4: return fetchOp<uint32_t>(h, op, value);
            case 8: return fetchOp<uint64_t>(h, op, value);
            default: unsupported("taille d'operation verrouillee");
        }
    }
    template <typename T>
    static uint64_t casOnce(uint8_t* h, uint64_t expected, uint64_t desired) {
        std::atomic_ref<T> ref(*reinterpret_cast<T*>(h));
        T e = static_cast<T>(expected);
        ref.compare_exchange_strong(e, static_cast<T>(desired));
        return e;  // value observed (== expected on success)
    }

    void execLocked(const Insn& in) {
        const Operand& d = in.op[0];
        const unsigned size = d.size;
        const uint64_t m = maskOf(size);
        const uint64_t carry = (s.rflags & flags::CF) ? 1 : 0;
        AluResult r{};
        switch (in.mnemonic) {
            case ZYDIS_MNEMONIC_ADD: case ZYDIS_MNEMONIC_SUB: {
                const uint64_t b = get(in.op[1]) & m;
                const bool isAdd = in.mnemonic == ZYDIS_MNEMONIC_ADD;
                const uint64_t old = atomicFetch(d, FetchOp::Add, isAdd ? b : (0 - b) & m);
                r = isAdd ? add(old, b, 0, size) : sub(old, b, 0, size);
                setStatus(r.flags);
                return;
            }
            case ZYDIS_MNEMONIC_AND: case ZYDIS_MNEMONIC_OR: case ZYDIS_MNEMONIC_XOR: {
                const uint64_t b = get(in.op[1]) & m;
                const FetchOp op = in.mnemonic == ZYDIS_MNEMONIC_AND  ? FetchOp::And
                                   : in.mnemonic == ZYDIS_MNEMONIC_OR ? FetchOp::Or
                                                                      : FetchOp::Xor;
                const uint64_t old = atomicFetch(d, op, b);
                const uint64_t v = op == FetchOp::And ? (old & b) : op == FetchOp::Or ? (old | b) : ((old ^ b) & m);
                setStatus(szp(v, size));
                return;
            }
            case ZYDIS_MNEMONIC_ADC: case ZYDIS_MNEMONIC_SBB: {  // need the carry: compare-and-swap loop
                const uint64_t b = get(in.op[1]) & m;
                const bool isAdc = in.mnemonic == ZYDIS_MNEMONIC_ADC;
                atomicUpdate(d, [&](uint64_t a) {
                    r = isAdc ? add(a, b, carry, size) : sub(a, b, carry, size);
                    return r.value;
                });
                setStatus(r.flags);
                return;
            }
            case ZYDIS_MNEMONIC_INC: case ZYDIS_MNEMONIC_DEC: {
                const bool inc = in.mnemonic == ZYDIS_MNEMONIC_INC;
                const uint64_t old = atomicFetch(d, FetchOp::Add, inc ? 1 : m);  // m = -1 at this size
                r = inc ? add(old, 1, 0, size) : sub(old, 1, 0, size);
                setStatus((r.flags & ~flags::CF) | (s.rflags & flags::CF));
                return;
            }
            case ZYDIS_MNEMONIC_NEG:
                atomicUpdate(d, [&](uint64_t a) {
                    r = sub(0, a, 0, size);
                    return r.value;
                });
                setStatus(r.flags);
                return;
            case ZYDIS_MNEMONIC_NOT: atomicUpdate(d, [&](uint64_t a) { return ~a & m; }); return;
            case ZYDIS_MNEMONIC_XADD: {
                const uint64_t b = get(in.op[1]) & m;
                const uint64_t old = atomicFetch(d, FetchOp::Add, b);
                r = add(old, b, 0, size);
                set(in.op[1], old);
                setStatus(r.flags);
                return;
            }
            case ZYDIS_MNEMONIC_XCHG: {
                // xchg mem, reg or xchg reg, mem
                const Operand& memOp = d.kind == OpKind::Mem ? d : in.op[1];
                const Operand& regOp = d.kind == OpKind::Mem ? in.op[1] : d;
                const uint64_t v = get(regOp) & maskOf(memOp.size);
                const uint64_t old = atomicFetch(memOp, FetchOp::Exchange, v);
                set(regOp, old);
                return;
            }
            case ZYDIS_MNEMONIC_CMPXCHG: {
                const uint64_t expected = s.gpr[reg::RAX] & m;
                const uint64_t desired = get(in.op[1]) & m;
                uint8_t* h = lockedTarget(d);
                uint64_t observed = 0;
                switch (size) {
                    case 1: observed = casOnce<uint8_t>(h, expected, desired); break;
                    case 2: observed = casOnce<uint16_t>(h, expected, desired); break;
                    case 4: observed = casOnce<uint32_t>(h, expected, desired); break;
                    default: observed = casOnce<uint64_t>(h, expected, desired); break;
                }
                r = sub(expected, observed, 0, size);
                if (observed != expected) set(Operand{OpKind::Gpr, static_cast<uint8_t>(size), reg::RAX}, observed);
                setStatus(r.flags);
                return;
            }
            default: unsupported("prefixe lock sur une instruction non prise en charge sous ce prefixe");
        }
    }

    // ---- one instruction ------------------------------------------------------------------
    void exec(const Insn& in) {
        if (in.status == Status::Invalid) stop(StopReason::Fault, "code operation invalide (#UD)");
        if (in.status == Status::Unsupported) unsupported(in.note);
        if (in.locked) {
            execLocked(in);
            return;
        }
        const Operand& d = in.op[0];
        switch (in.mnemonic) {
            case ZYDIS_MNEMONIC_NOP: case ZYDIS_MNEMONIC_ENDBR64: case ZYDIS_MNEMONIC_PAUSE: return;
            case ZYDIS_MNEMONIC_MOV: set(d, get(in.op[1])); return;
            case ZYDIS_MNEMONIC_MOVZX: set(d, get(in.op[1])); return;
            case ZYDIS_MNEMONIC_MOVSX: case ZYDIS_MNEMONIC_MOVSXD: set(d, sext(get(in.op[1]), in.op[1].size)); return;
            case ZYDIS_MNEMONIC_LEA: set(d, ea(in.op[1])); return;
            case ZYDIS_MNEMONIC_XCHG: {
                const uint64_t a = get(d), b = get(in.op[1]);
                // Memory operand first: if it faults, no register has changed.
                if (d.kind == OpKind::Mem) {
                    set(d, b);
                    set(in.op[1], a);
                } else {
                    set(in.op[1], a);
                    set(d, b);
                }
                return;
            }
            case ZYDIS_MNEMONIC_CBW: { uint64_t& r = s.gpr[reg::RAX]; r = (r & ~0xFFFFULL) | (sext(r & 0xFF, 1) & 0xFFFF); return; }
            case ZYDIS_MNEMONIC_CWDE: { uint64_t& r = s.gpr[reg::RAX]; r = sext(r & 0xFFFF, 2) & 0xFFFFFFFFULL; return; }
            case ZYDIS_MNEMONIC_CDQE: { uint64_t& r = s.gpr[reg::RAX]; r = sext(r & 0xFFFFFFFFULL, 4); return; }
            case ZYDIS_MNEMONIC_CWD: {
                const uint64_t sign = (s.gpr[reg::RAX] & 0x8000) ? 0xFFFF : 0;
                s.gpr[reg::RDX] = (s.gpr[reg::RDX] & ~0xFFFFULL) | sign;
                return;
            }
            case ZYDIS_MNEMONIC_CDQ: s.gpr[reg::RDX] = (s.gpr[reg::RAX] & 0x80000000ULL) ? 0xFFFFFFFFULL : 0; return;
            case ZYDIS_MNEMONIC_CQO: s.gpr[reg::RDX] = (s.gpr[reg::RAX] >> 63) ? ~0ULL : 0; return;
            case ZYDIS_MNEMONIC_MFENCE: case ZYDIS_MNEMONIC_LFENCE: case ZYDIS_MNEMONIC_SFENCE:
                std::atomic_thread_fence(std::memory_order_seq_cst);
                return;
            case ZYDIS_MNEMONIC_XADD: {  // not locked: plain read-modify-write
                const unsigned size = d.size;
                const uint64_t a = get(d), b = get(in.op[1]);
                const AluResult r = add(a, b, 0, size);
                if (d.kind == OpKind::Mem) {  // memory first (precise faults); registers: destination last
                    set(d, r.value);
                    set(in.op[1], a);
                } else {
                    set(in.op[1], a);
                    set(d, r.value);
                }
                setStatus(r.flags);
                return;
            }
            case ZYDIS_MNEMONIC_CMPXCHG: {  // not locked
                const unsigned size = d.size;
                const uint64_t acc = s.gpr[reg::RAX] & maskOf(size);
                const uint64_t v = get(d);
                const AluResult r = sub(acc, v, 0, size);
                if (v == acc) {
                    set(d, get(in.op[1]));
                } else {
                    if (d.kind == OpKind::Mem) set(d, v);  // the destination is written back (may fault)
                    set(Operand{OpKind::Gpr, static_cast<uint8_t>(size), reg::RAX}, v);
                }
                setStatus(r.flags);
                return;
            }

            case ZYDIS_MNEMONIC_ADD: case ZYDIS_MNEMONIC_ADC: case ZYDIS_MNEMONIC_SUB: case ZYDIS_MNEMONIC_SBB:
            case ZYDIS_MNEMONIC_CMP: case ZYDIS_MNEMONIC_AND: case ZYDIS_MNEMONIC_OR: case ZYDIS_MNEMONIC_XOR:
            case ZYDIS_MNEMONIC_TEST:
                binaryAlu(in);
                return;
            case ZYDIS_MNEMONIC_INC: case ZYDIS_MNEMONIC_DEC: {
                const AluResult r = in.mnemonic == ZYDIS_MNEMONIC_INC ? add(get(d), 1, 0, d.size) : sub(get(d), 1, 0, d.size);
                set(d, r.value);
                setStatus((r.flags & ~flags::CF) | (s.rflags & flags::CF));  // CF preserved
                return;
            }
            case ZYDIS_MNEMONIC_NEG: {
                const AluResult r = sub(0, get(d), 0, d.size);
                set(d, r.value);
                setStatus(r.flags);
                return;
            }
            case ZYDIS_MNEMONIC_NOT: set(d, ~get(d)); return;
            case ZYDIS_MNEMONIC_SHL: case ZYDIS_MNEMONIC_SHR: case ZYDIS_MNEMONIC_SAR:
            case ZYDIS_MNEMONIC_ROL: case ZYDIS_MNEMONIC_ROR:
                shift(in, get(in.op[1]));
                return;
            case ZYDIS_MNEMONIC_IMUL: {
                if (in.count == 1) {
                    multiplyOneOperand(in, true);
                    return;
                }
                const unsigned size = d.size;
                const Operand& a = in.count == 3 ? in.op[1] : in.op[0];
                const Operand& b = in.count == 3 ? in.op[2] : in.op[1];
                const uint64_t x = sext(get(a), a.size), y = sext(get(b), b.size);
                uint64_t lo = 0;
                bool overflow = false;
                if (size == 8) {
                    const uint64_t hi = mulS128(x, y, lo);
                    overflow = hi != static_cast<uint64_t>(static_cast<int64_t>(lo) >> 63);
                } else {
                    lo = static_cast<uint64_t>(static_cast<int64_t>(x) * static_cast<int64_t>(y));
                    overflow = sext(lo & maskOf(size), size) != lo;
                }
                set(d, lo);
                uint64_t f = szp(lo, size) & ~flags::AF;
                if (overflow) f |= flags::CF | flags::OF;
                setStatus(f);
                return;
            }
            case ZYDIS_MNEMONIC_MUL: multiplyOneOperand(in, false); return;
            case ZYDIS_MNEMONIC_DIV: divide(in, false); return;
            case ZYDIS_MNEMONIC_IDIV: divide(in, true); return;
            case ZYDIS_MNEMONIC_MULX: {
                const unsigned size = d.size;
                const uint64_t a = s.gpr[reg::RDX] & maskOf(size), b = get(in.op[2]);
                uint64_t lo = 0, hi = 0;
                if (size == 8) {
                    hi = mulU128(a, b, lo);
                } else {
                    const uint64_t full = a * b;
                    lo = full & 0xFFFFFFFFULL;
                    hi = full >> 32;
                }
                set(in.op[1], lo);  // low half first: if both destinations are equal, the high half wins
                set(d, hi);
                return;
            }
            case ZYDIS_MNEMONIC_SHLX: case ZYDIS_MNEMONIC_SHRX: case ZYDIS_MNEMONIC_SARX: {
                const unsigned size = d.size;
                const unsigned c = static_cast<unsigned>(get(in.op[2]) & (size == 8 ? 63 : 31));
                const uint64_t a = get(in.op[1]);
                uint64_t r = 0;
                if (in.mnemonic == ZYDIS_MNEMONIC_SHLX) r = a << c;
                else if (in.mnemonic == ZYDIS_MNEMONIC_SHRX) r = a >> c;
                else r = static_cast<uint64_t>(static_cast<int64_t>(sext(a, size)) >> c);
                set(d, r & maskOf(size));
                return;
            }
            case ZYDIS_MNEMONIC_RORX: {
                const unsigned bits = d.size * 8;
                const unsigned c = static_cast<unsigned>(in.op[2].imm) % bits;
                const uint64_t a = get(in.op[1]);
                set(d, c ? ((a >> c) | (a << (bits - c))) & maskOf(d.size) : a);
                return;
            }
            case ZYDIS_MNEMONIC_ANDN: {
                const uint64_t r = ~get(in.op[1]) & get(in.op[2]) & maskOf(d.size);
                set(d, r);
                setStatus(szp(r, d.size) & (flags::ZF | flags::SF));  // CF = OF = 0
                return;
            }
            case ZYDIS_MNEMONIC_POPCNT: {
                const uint64_t v = get(in.op[1]);
                set(d, static_cast<uint64_t>(std::popcount(v)));
                setStatus(v == 0 ? flags::ZF : 0);
                return;
            }
            case ZYDIS_MNEMONIC_LZCNT: case ZYDIS_MNEMONIC_TZCNT: {
                const unsigned bits = d.size * 8;
                const uint64_t v = get(in.op[1]);
                uint64_t r = bits;
                if (v != 0) {
                    r = in.mnemonic == ZYDIS_MNEMONIC_TZCNT ? static_cast<uint64_t>(std::countr_zero(v))
                                                            : static_cast<uint64_t>(std::countl_zero(v)) - (64 - bits);
                }
                set(d, r);
                uint64_t f = s.rflags & (flags::PF | flags::AF | flags::SF | flags::OF);
                if (v == 0) f |= flags::CF;
                if (r == 0) f |= flags::ZF;
                setStatus(f);
                return;
            }

            case ZYDIS_MNEMONIC_PUSH: {
                const unsigned size = in.opWidth ? in.opWidth : 8;
                push(get(d) & maskOf(size), size);
                return;
            }
            case ZYDIS_MNEMONIC_POP: {
                const unsigned size = in.opWidth ? in.opWidth : 8;
                const uint64_t oldSp = s.gpr[reg::RSP];
                const uint64_t v = pop(size);
                try {
                    set(d, v);  // a memory destination is addressed with the incremented RSP
                } catch (...) {
                    s.gpr[reg::RSP] = oldSp;
                    throw;
                }
                return;
            }
            case ZYDIS_MNEMONIC_LEAVE: {
                const uint64_t frame = s.gpr[reg::RBP];
                const uint64_t saved = load(frame, 8);
                s.gpr[reg::RSP] = frame + 8;
                s.gpr[reg::RBP] = saved;
                return;
            }
            case ZYDIS_MNEMONIC_JMP: s.rip = d.kind == OpKind::Imm ? d.imm : get(d); return;
            case ZYDIS_MNEMONIC_CALL: {
                const uint64_t target = d.kind == OpKind::Imm ? d.imm : get(d);
                push(in.next);
                s.rip = target;
                return;
            }
            case ZYDIS_MNEMONIC_RET: {
                const uint64_t target = pop();
                if (in.count == 1) s.gpr[reg::RSP] += d.imm & 0xFFFF;
                s.rip = target;
                return;
            }
            case ZYDIS_MNEMONIC_JRCXZ: if (s.gpr[reg::RCX] == 0) s.rip = d.imm; return;
            case ZYDIS_MNEMONIC_SYSCALL:
                s.gpr[reg::RCX] = in.next;
                s.gpr[reg::R11] = s.rflags;
                if (!cpu.syscall_) stop(StopReason::Fault, "syscall sans gestionnaire d'appels systeme");
                cpu.syscall_(cpu);
                return;
            case ZYDIS_MNEMONIC_INT3: stop(StopReason::Fault, "point d'arret int3 (#BP)");
            case ZYDIS_MNEMONIC_UD2: stop(StopReason::Fault, "instruction ud2 (#UD)");
            case ZYDIS_MNEMONIC_HLT: stop(StopReason::Fault, "instruction privilegiee hlt (#GP)");
            default: break;
        }
        if (in.cond >= 0) {
            const bool taken = condition(in.cond);
            if (in.condKind == 'j') {
                if (taken) s.rip = d.imm;
            } else if (in.condKind == 's') {
                set(d, taken ? 1 : 0);
            } else {  // cmovcc: the source is always read; 32-bit forms always zero-extend
                const uint64_t v = get(in.op[1]);
                set(d, taken ? v : get(d));
            }
            return;
        }
        if (in.vlen) {
            execVector(in);
            return;
        }
        unsupported("instruction hors du sous-ensemble implemente");
    }

    void compile(Block& b) {
        b.jitTried = true;
        const unsigned n = static_cast<unsigned>(std::min<std::size_t>(b.insns.size(), jitMaxBlock));
        bool full = false;
        b.jit = jitEngine->translate(b.insns.front().address, n, full);
        if (full) {  // code cache full: start again from an empty cache
            resetJit();
            b.jitTried = true;
            b.jit = jitEngine->translate(b.insns.front().address, n, full);
        }
    }
    void resetJit() {
        for (auto& [address, block] : cache) {
            block.jit = nullptr;
            block.jitTried = false;
            block.hits = 0;
        }
        if (jitEngine) jitEngine->flush();
    }

    StopInfo run(uint64_t maxInstructions) {
        StopInfo info;
        exitRequested = false;
        pauseRequested = false;
        // Flush only if mappings or permissions changed since the TLB was filled.
        if (const uint64_t g = mem.generation(); g != tlbGeneration) {
            tlb.fill(TlbEntry{});
            tlbGeneration = g;
        }
        if (jitEngine) jitEngine->syncGeneration(tlbGeneration);
        uint64_t done = 0;
        const Insn* current = nullptr;
        try {
            const Block* b = nullptr;
            while (done < maxInstructions) {
                if (interrupt && interrupt->load(std::memory_order_relaxed)) [[unlikely]] {
                    info.reason = StopReason::Interrupted;
                    info.address = s.rip;
                    cpu.executed_ += done;
                    return info;
                }
                current = nullptr;  // a fault in blockAt() is an instruction-fetch fault at s.rip
                const Block* nb = nullptr;
                if (b && b->cached) {  // chained successor?
                    if (b->nextAddress[0] == s.rip) nb = b->next[0];
                    else if (b->nextAddress[1] == s.rip) nb = b->next[1];
                }
                if (!nb) {
                    nb = &blockAt(s.rip);
                    if (b && b->cached && nb->cached) {
                        Block& from = const_cast<Block&>(*b);
                        from.nextAddress[from.nextVictim] = s.rip;
                        from.next[from.nextVictim] = nb;
                        from.nextVictim ^= 1;
                    }
                }
                b = nb;
                std::size_t first = 0;  // first instruction left to the interpreter
                if (jitEngine && b->cached && traceDepth == 0) {
                    Block& mb = const_cast<Block&>(*b);
                    if (!mb.jitTried && ++mb.hits >= jitThreshold) compile(mb);
                    // Entered only if the budget covers the whole translated prefix (exact counts).
                    if (mb.jit && maxInstructions - done >= mb.jit->count) {
                        const jit::ExitInfo ex = jitEngine->execute(*mb.jit, s, maxInstructions - done);
                        done += ex.executed;
                        if (ex.miss) jitEngine->fillTlb();
                        // Left inside this block (TLB miss, untranslated instruction): the
                        // interpreter goes on from there; otherwise dispatch on the new RIP.
                        if (ex.block != mb.jit || ex.completed >= mb.insns.size() ||
                            s.rip != mb.insns[ex.completed].address) {
                            continue;
                        }
                        first = ex.completed;
                    }
                }
                const std::size_t count = b->insns.size();
                const bool whole = maxInstructions - done >= count - first && traceDepth == 0;
                for (std::size_t k = first; k < count; ++k) {
                    const Insn& in = b->insns[k];
                    if (!whole) {
                        if (done >= maxInstructions) break;
                        if (traceDepth) {
                            trace[tracePos] = in.address;
                            tracePos = (tracePos + 1) % traceDepth;
                        }
                    }
                    current = &in;
                    s.rip = in.next;
                    exec(in);
                    ++done;
                    if (exitRequested || pauseRequested) [[unlikely]] {
                        info.reason = exitRequested ? StopReason::Exited : StopReason::Paused;
                        info.exitCode = exitCode;
                        info.address = in.address;
                        cpu.executed_ += done;
                        return info;
                    }
                }
            }
            info.reason = StopReason::InstructionLimit;
            info.address = s.rip;
        } catch (const GuestStop& e) {
            if (current) s.rip = current->address;  // precise: the instruction did not complete
            info.reason = e.reason;
            info.address = s.rip;
            info.message = e.message;
        }
        cpu.executed_ += done;
        return info;
    }
};

// ---------------------------------------------------------------------------
X86Interpreter::X86Interpreter(emu::GuestMemory& memory) : memory_(memory), engine_(std::make_unique<Engine>(*this)) {}
X86Interpreter::~X86Interpreter() = default;

StopInfo X86Interpreter::run(uint64_t maxInstructions) {
    StopInfo info = engine_->run(maxInstructions);
    if (info.reason == StopReason::Fault || info.reason == StopReason::Unsupported) {
        // Describe the instruction (text and bytes) from guest memory.
        uint8_t bytes[15] = {};
        std::size_t got = 0;
        while (got < sizeof(bytes) && memory_.peek(info.address + got, std::span<uint8_t>(bytes + got, 1))) ++got;
        std::string where = std::format(" - a 0x{:X}", info.address);
        if (got) {
            const auto ins = disassemble(std::span<const uint8_t>(bytes, got), info.address, 1);
            if (!ins.empty()) where += std::format(" : {} [{}]", ins[0].text, bytesToHex(ins[0]));
        }
        info.message = (info.reason == StopReason::Unsupported ? "instruction non prise en charge par l'interpreteur (" +
                                                                    info.message + ")"
                                                              : info.message) +
                       where;
    }
    return info;
}

void X86Interpreter::requestPause() { engine_->pauseRequested = true; }

void X86Interpreter::setInterruptFlag(const std::atomic<bool>* flag) { engine_->interrupt = flag; }

void X86Interpreter::requestExit(int64_t code) {
    engine_->exitRequested = true;
    engine_->exitCode = code;
}

void X86Interpreter::fail(std::string message) { stop(StopReason::Fault, std::move(message)); }

std::size_t X86Interpreter::cachedBlocks() const { return engine_->cache.size(); }
void X86Interpreter::flushCodeCache() {
    engine_->cache.clear();
    engine_->flushTlb();
    if (engine_->jitEngine) {
        engine_->jitEngine->flush();
        engine_->jitEngine->flushTlb();
    }
}

bool X86Interpreter::setJit(const JitOptions& options) {
    Engine& e = *engine_;
    e.resetJit();
    e.jitEngine.reset();
    if (!options.enabled || !jit::unavailableReason().empty()) return !options.enabled;
    e.jitEngine = std::make_unique<jit::Engine>(memory_);
    if (!e.jitEngine->ready()) {
        e.jitEngine.reset();
        return false;
    }
    e.jitThreshold = std::max(1U, options.threshold);
    e.jitMaxBlock = std::clamp(options.maxBlockInstructions, 1U, 64U);
    return true;
}

bool X86Interpreter::jitEnabled() const { return engine_->jitEngine != nullptr; }

jit::Stats X86Interpreter::jitStats() const { return engine_->jitEngine ? engine_->jitEngine->stats() : jit::Stats{}; }

void X86Interpreter::setTraceDepth(std::size_t depth) {
    engine_->traceDepth = depth;
    engine_->trace.assign(depth, 0);
    engine_->tracePos = 0;
}

std::vector<uint64_t> X86Interpreter::recentInstructions() const {
    std::vector<uint64_t> out;
    const Engine& e = *engine_;
    for (std::size_t i = 0; i < e.traceDepth; ++i) {
        const uint64_t a = e.trace[(e.tracePos + i) % e.traceDepth];
        if (a) out.push_back(a);
    }
    return out;
}

std::vector<std::string> X86Interpreter::supportedMnemonics() {
    std::vector<std::string> out;
    for (ZydisMnemonic m : kSupported) out.emplace_back(ZydisMnemonicGetString(m));
    return out;
}

}  // namespace ps5v::x86
