#include <gtest/gtest.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

#include "loader/ElfLoader.h"
#include "x86/X86Disassembler.h"

using namespace ps5v;
namespace fs = std::filesystem;

namespace {

// One instruction line of `llvm-objdump -d -M intel --no-leading-headers`.
struct ReferenceLine {
    uint64_t address = 0;
    std::size_t length = 0;
    std::string text;  // "mnemonic\toperands"
};

std::vector<ReferenceLine> readReference(const std::string& name) {
    std::ifstream f(fs::path(PS5V_X86_DIR) / "expected" / (name + ".objdump.txt"));
    EXPECT_TRUE(f.good()) << name;
    // "    1210: 55                           \tpush\trbp"
    static const std::regex line(R"(^\s*([0-9a-f]+):\s((?:[0-9a-f]{2} )*[0-9a-f]{2})\s*(?:\t(.*))?$)");
    std::vector<ReferenceLine> out;
    std::string s;
    while (std::getline(f, s)) {
        std::smatch m;
        if (!std::regex_match(s, m, line)) continue;  // headers, "<symbol>:" lines, blank lines
        ReferenceLine r;
        r.address = std::stoull(m[1].str(), nullptr, 16);
        r.length = (m[2].str().size() + 1) / 3;
        r.text = m[3].str();
        out.push_back(std::move(r));
    }
    return out;
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

// Puts both syntaxes in one canonical form. Only pure presentation choices are
// erased (spacing, symbol comments, `movabs` spelling, order of `scale*index`);
// mnemonics, registers, sizes and values must match.
std::string normalize(std::string s) {
    s = lower(std::move(s));
    if (auto p = s.find('#'); p != std::string::npos) s.erase(p);        // "# 0x2011f0" comments
    static const std::regex symbol(R"(<[^>]*>)"), segment(R"(\b(cs|ds|es|ss):)"), spaces(R"(\s+)"),
        trim(R"(^\s+|\s+$)"), movabs(R"(^movabs )"), operators(R"( ?([-+*,\[\]:]) ?)"),
        scale(R"(\b([1248])\*([a-z0-9]+))"), scaleOne(R"(\*1\b)");
    s = std::regex_replace(s, symbol, "");  // "<_start+0x30>"
    // CS/DS/ES/SS overrides are ignored by the CPU in 64-bit mode (Intel SDM
    // vol. 1, 3.3.7.1): llvm-objdump prints them, Zydis drops them.
    s = std::regex_replace(s, segment, "");
    s = std::regex_replace(s, spaces, " ");
    s = std::regex_replace(s, trim, "");
    s = std::regex_replace(s, movabs, "mov ");
    s = std::regex_replace(s, operators, "$1");  // spacing around operators
    s = std::regex_replace(s, scale, "$2*$1");   // "4*rdi" -> "rdi*4"
    s = std::regex_replace(s, scaleOne, "");
    // Condition-code synonyms (same opcode): je/jz, jae/jnb, ... for j/set/cmov.
    static const std::pair<const char*, const char*> kSynonyms[] = {
        {"nz", "ne"}, {"z", "e"}, {"nb", "ae"}, {"nbe", "a"}, {"nl", "ge"}, {"nle", "g"}};
    static const std::regex cc(R"(^(j|set|cmov)([a-z]+)\b)");
    std::smatch m;
    if (std::regex_search(s, m, cc)) {
        for (const auto& [zydis, llvm] : kSynonyms) {
            if (m[2].str() == zydis) {
                s = m[1].str() + llvm + m.suffix().str();
                break;
            }
        }
    }
    return s;
}

loader::ElfImage load(const std::string& name) {
    std::ifstream f(fs::path(PS5V_X86_DIR) / "bin" / (name + ".elf"), std::ios::binary);
    const std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
    auto r = loader::parseElf64(bytes);
    EXPECT_TRUE(r) << name;
    return r ? std::move(r).value() : loader::ElfImage{};
}

const char* kBinaries[] = {"hello-static",       "hello-pie",       "fibonacci-static", "fibonacci-pie",
                           "relocations-static", "relocations-pie", "simd-static",      "simd-pie",
                           "benchmark-static",   "benchmark-pie"};

}  // namespace

TEST(X86DisassemblerTest, MatchesLlvmObjdumpOnEveryTestProgram) {
    std::size_t total = 0, identical = 0;
    for (const char* name : kBinaries) {
        const auto reference = readReference(name);
        ASSERT_FALSE(reference.empty()) << name;
        const auto ranges = x86::disassembleExecutable(load(name));
        std::vector<x86::Instruction> ours;
        for (const auto& r : ranges) ours.insert(ours.end(), r.instructions.begin(), r.instructions.end());
        ASSERT_EQ(ours.size(), reference.size()) << name;
        std::size_t mismatches = 0;
        for (std::size_t i = 0; i < ours.size(); ++i) {
            const auto& a = ours[i];
            const auto& b = reference[i];
            EXPECT_EQ(a.address, b.address) << name << " #" << i;
            EXPECT_EQ(a.length, b.length) << name << " @" << std::hex << b.address;
            EXPECT_TRUE(a.valid) << name << " @" << std::hex << b.address;
            const std::string x = normalize(a.text), y = normalize(b.text);
            if (x != y && mismatches++ < 40) {
                ADD_FAILURE() << name << " @0x" << std::hex << b.address << "\n  Zydis      : " << a.text
                              << "\n  llvm-objdump: " << b.text << "\n  (" << x << " | " << y << ")";
            }
        }
        total += ours.size();
        for (std::size_t i = 0; i < ours.size(); ++i) {
            // Identical once spacing and symbol comments are removed (no other rule).
            auto strip = [](std::string t) {
                static const std::regex symbol(R"(<[^>]*>)"), spaces(R"(\s+)");
                t = lower(std::move(t));
                if (auto p = t.find('#'); p != std::string::npos) t.erase(p);
                return std::regex_replace(std::regex_replace(t, symbol, ""), spaces, "");
            };
            if (strip(ours[i].text) == strip(reference[i].text)) ++identical;
        }
    }
    EXPECT_GT(total, 1500U);  // every reference listing was compared
    std::cout << "[ x86 ] " << total << " instructions comparees a llvm-objdump, " << identical
              << " identiques sans aucune normalisation autre que les espaces\n";
}

TEST(X86DisassemblerTest, NormalizationKeepsRealDifferences) {
    // The comparison must not hide a wrong decode.
    EXPECT_NE(normalize("mov eax, 0x1"), normalize("mov\teax, 0x2"));
    EXPECT_NE(normalize("jz 0x10"), normalize("jne\t0x10"));
    EXPECT_NE(normalize("mov qword ptr [rax], rbx"), normalize("mov\tdword ptr [rax], ebx"));
    EXPECT_NE(normalize("lea rdi, [rax+r9*2]"), normalize("lea\trdi, [rax + r9]"));
    EXPECT_EQ(normalize("jz 0x201213"), normalize("je\t0x201213 <memset+0xa3>"));
    EXPECT_EQ(normalize("lea rdi, [rax+r9*1]"), normalize("lea\trdi, [rax + r9]"));
    EXPECT_EQ(normalize("nop word ptr [rax+rax*1]"), normalize("nop\tword ptr cs:[rax + rax]"));
}

TEST(X86DisassemblerTest, BranchTargetsUseTheGuestAddress) {
    const uint8_t code[] = {0xEB, 0x00,                          // jmp +0
                            0xE8, 0xFB, 0xFF, 0xFF, 0xFF,        // call -5
                            0x48, 0x8D, 0x05, 0x10, 0x00, 0x00, 0x00};  // lea rax, [rip+0x10]
    const auto ins = x86::disassemble(code, 0x8'0000'1000ULL);
    ASSERT_EQ(ins.size(), 3U);
    EXPECT_EQ(ins[0].text, "jmp 0x800001002");
    EXPECT_EQ(ins[1].text, "call 0x800001002");
    EXPECT_EQ(ins[2].text, "lea rax, [rip+0x10]");
    EXPECT_EQ(ins[2].address, 0x8'0000'1007ULL);
    EXPECT_EQ(x86::bytesToHex(ins[2]), "48 8d 05 10 00 00 00");
}

TEST(X86DisassemblerTest, InvalidOrTruncatedBytesAreShownAndSkipped) {
    // 0x06 (push es) does not exist in 64-bit mode; the last instruction is cut.
    const uint8_t code[] = {0x06, 0x90, 0x48, 0x89};
    const auto ins = x86::disassemble(code, 0x1000);
    ASSERT_EQ(ins.size(), 4U);
    EXPECT_FALSE(ins[0].valid);
    EXPECT_EQ(ins[0].text, ".byte 0x06");
    EXPECT_TRUE(ins[1].valid);
    EXPECT_EQ(ins[1].text, "nop");
    EXPECT_FALSE(ins[2].valid);
    EXPECT_EQ(ins[2].text, ".byte 0x48");
    EXPECT_EQ(ins[3].text, ".byte 0x89");
}

TEST(X86DisassemblerTest, RandomBytesNeverCrashAndCoverTheInput) {
    uint64_t state = 0x9E3779B97F4A7C15ULL;
    std::vector<uint8_t> bytes(64 * 1024);
    for (auto& b : bytes) {
        state ^= state << 13, state ^= state >> 7, state ^= state << 17;
        b = static_cast<uint8_t>(state);
    }
    const auto ins = x86::disassemble(bytes, 0x400000);
    std::size_t covered = 0;
    for (const auto& i : ins) {
        ASSERT_GE(i.length, 1U);
        ASSERT_LE(i.length, 15U);
        ASSERT_EQ(i.address, 0x400000 + covered);
        covered += i.length;
    }
    EXPECT_EQ(covered, bytes.size());
    EXPECT_EQ(x86::disassemble(bytes, 0, 10).size(), 10U);  // limit honoured
}

TEST(X86DisassemblerTest, PositionIndependentCodeIsShownAtItsLoadAddress) {
    const auto image = load("hello-pie");
    const auto at0 = x86::disassembleExecutable(image);
    const auto atBase = x86::disassembleExecutable(image, loader::kDefaultPieBase);
    ASSERT_EQ(at0.size(), atBase.size());
    ASSERT_FALSE(at0.empty());
    EXPECT_EQ(at0[0].name, ".text");
    EXPECT_EQ(atBase[0].start, at0[0].start + loader::kDefaultPieBase);
    ASSERT_EQ(at0[0].instructions.size(), atBase[0].instructions.size());
    // RIP-relative operands stay relative: identical text; only addresses move.
    for (std::size_t i = 0; i < at0[0].instructions.size(); ++i) {
        const auto& a = at0[0].instructions[i];
        const auto& b = atBase[0].instructions[i];
        EXPECT_EQ(b.address, a.address + loader::kDefaultPieBase);
        if (a.mnemonic.front() != 'j' && a.mnemonic != "call") {
            EXPECT_EQ(a.text, b.text);
        }
    }
    EXPECT_NE(std::string(x86::decoderVersion()).find("Zydis 4.1"), std::string::npos);
}
