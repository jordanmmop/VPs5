#include <gtest/gtest.h>

#include <string>

#include "emulator/cpu/Assembler.h"
#include "emulator/cpu/Disassembler.h"
#include "emulator/cpu/Isa.h"
#include "emulator/memory/GuestMemory.h"
#include "emulator/system/Abi.h"

using namespace ps5v::emu;
using namespace ps5v::emu::pvx;

namespace {

uint32_t wordAt(const ProgramImage& img, std::size_t index) {
    const auto& d = img.segments.at(0).data;
    const std::size_t o = index * 4;
    return uint32_t{d.at(o)} | (uint32_t{d.at(o + 1)} << 8) | (uint32_t{d.at(o + 2)} << 16) |
           (uint32_t{d.at(o + 3)} << 24);
}

AssemblyResult asmOk(const std::string& src) {
    auto r = assemble(src);
    EXPECT_TRUE(r.ok()) << r.errorReport("test");
    return r;
}

std::string firstError(const std::string& src) {
    auto r = assemble(src);
    EXPECT_FALSE(r.ok());
    return r.errors.empty() ? std::string{} : r.errors.front().message;
}

}  // namespace

TEST(AssemblerTest, EncodesEveryFormat) {
    auto r = asmOk(R"(
    _start:
        NOP
        ADD r1, r2, r3
        ADDI r4, r5, -2
        LD64 r6, [sp+16]
        ST8 r7, [r8-1]
        BEQ r1, r2, _start
        JMP _start
        SYSCALL 7
        MTCR cr0, r9
        MFCR r10, cr2
        PUSH r11
    )");
    const auto& img = r.image;
    EXPECT_EQ(wordAt(img, 0), encode(op::NOP));
    EXPECT_EQ(wordAt(img, 1), encodeR(op::ADD, 1, 2, 3));
    EXPECT_EQ(wordAt(img, 2), encode(op::ADDI, 4, 5, 0xFFFE));
    EXPECT_EQ(wordAt(img, 3), encode(op::LD64, 6, 15, 16));
    EXPECT_EQ(wordAt(img, 4), encode(op::ST8, 7, 8, 0xFFFF));
    EXPECT_EQ(wordAt(img, 5), encode(op::BEQ, 1, 2, static_cast<uint32_t>(-6) & 0xFFFF));
    EXPECT_EQ(wordAt(img, 6), encodeJ(op::JMP, -7));
    EXPECT_EQ(wordAt(img, 7), encode(op::SYSCALL, 0, 0, 7));
    EXPECT_EQ(wordAt(img, 8), encode(op::MTCR, 0, 9));
    EXPECT_EQ(wordAt(img, 9), encode(op::MFCR, 10, 2));
    EXPECT_EQ(wordAt(img, 10), encode(op::PUSH, 11));
}

TEST(AssemblerTest, DisassemblerRoundTripsEveryInstruction) {
    // Assemble one instance of every instruction, disassemble it, re-assemble
    // the text and compare the encodings.
    std::string src = "_start:\n";
    for (const OpInfo& info : allOps()) {
        std::string line(info.mnemonic);
        switch (info.format) {
            case Format::None: break;
            case Format::Rd:
            case Format::Rs: line += " r3"; break;
            case Format::RdRs: line += " r1, r2"; break;
            case Format::RdRsRt: line += " r1, r2, r3"; break;
            case Format::RdImm: line += info.unsignedImm ? " r4, 0x1234" : " r4, -1234"; break;
            case Format::RdRsImm: line += info.unsignedImm ? " r4, r5, 12" : " r4, r5, -12"; break;
            case Format::Load:
            case Format::Store: line += " r6, [r7+24]"; break;
            case Format::Branch: line += " r1, r2, _start"; break;
            case Format::Jump: line += " _start"; break;
            case Format::Imm16: line += " 3"; break;
            case Format::CrWrite: line += " cr1, r2"; break;
            case Format::CrRead: line += " r2, cr4"; break;
            case Format::Atomic: line += " r1, r2, [r3]"; break;
        }
        src += "    " + line + "\n";
    }
    const auto first = asmOk(src);
    std::string again = "_start:\n";
    const auto& seg = first.image.segments.at(0);
    for (std::size_t i = 0; i < allOps().size(); ++i) {
        again += "    " + disassemble(wordAt(first.image, i), seg.address + i * 4) + "\n";
    }
    const auto second = asmOk(again);
    EXPECT_EQ(first.image.segments.at(0).data, second.image.segments.at(0).data) << again;
}

TEST(AssemblerTest, ExpressionsConstantsAndPredefinedSymbols) {
    auto r = asmOk(R"(
        .equ A, 3
        .equ B, (A + 1) * 2 - 1    ; 7
        .equ C, 1 << 4 | 0b11 & ~1  ; 16 | (3 & ~1) = 18
        .equ D, 'A' + 0x10
        .equ E, -B % 4
    _start:
        LI r1, B
        LI r2, C
        LI r3, D
        LI r4, E
        LA r5, CONSOLE_DATA
        LI r6, FB_WIDTH * FB_HEIGHT / 100
    )");
    EXPECT_EQ(r.symbols.at("B"), 7U);
    EXPECT_EQ(r.symbols.at("C"), 18U);
    EXPECT_EQ(r.symbols.at("D"), 0x51U);
    EXPECT_EQ(static_cast<int64_t>(r.symbols.at("E")), -3);
    EXPECT_EQ(wordAt(r.image, 5), encode(op::ORI, 5, 5, static_cast<uint32_t>(ps5v::emu::abi::kConsoleBase & 0xFFFF)));
    EXPECT_EQ(wordAt(r.image, 6), encode(op::LI, 6, 0, 576));
}

TEST(AssemblerTest, LaysOutSectionsAndEntryPoint) {
    auto r = asmOk(R"(
        .title "Titre"
        .author "Auteur"
        .description "Desc \"citee\""
        NOP
    main:
        LA r1, value
        HALT
        .data
    value: .dword 0x1122334455667788
    text:  .asciz "ab\n"
        .entry main
    )");
    const auto& img = r.image;
    ASSERT_EQ(img.segments.size(), 2U);
    EXPECT_EQ(img.segments[0].address, ps5v::emu::abi::kDefaultLoadAddress);
    EXPECT_EQ(img.segments[0].permissions, ps5v::emu::perm::RX);
    EXPECT_EQ(img.segments[1].address, ps5v::emu::abi::kDefaultLoadAddress + 0x1000);  // next page
    EXPECT_EQ(img.segments[1].permissions, ps5v::emu::perm::RW);
    EXPECT_EQ(img.entryPoint, ps5v::emu::abi::kDefaultLoadAddress + 4);
    EXPECT_EQ(r.symbols.at("value"), ps5v::emu::abi::kDefaultLoadAddress + 0x1000);
    EXPECT_EQ(r.symbols.at("text"), ps5v::emu::abi::kDefaultLoadAddress + 0x1008);
    EXPECT_EQ(img.segments[1].data.size(), 12U);
    EXPECT_EQ(img.segments[1].data[0], 0x88);
    EXPECT_EQ(img.segments[1].data[10], '\n');
    EXPECT_EQ(img.title, "Titre");
    EXPECT_EQ(img.description, "Desc \"citee\"");
}

TEST(AssemblerTest, OrgAlignAndSpace) {
    auto r = asmOk(R"(
        .org 0x20000
    _start:
        HALT
        .data
        .org 0x30000
        .byte 1
        .align 8
    aligned: .space 3, 0xAA
        .half 0xBEEF
    )");
    EXPECT_EQ(r.image.entryPoint, 0x20000U);
    EXPECT_EQ(r.symbols.at("aligned"), 0x30008U);
    const auto& d = r.image.segments.at(1).data;
    ASSERT_EQ(d.size(), 13U);
    EXPECT_EQ(d[8], 0xAA);
    EXPECT_EQ(d[11], 0xEF);
}

TEST(AssemblerTest, CommentsDoNotBreakStrings) {
    auto r = asmOk("_start: HALT // fin\n .data\n s: .asciz \"a;b//c\" ; commentaire\n c: .byte ';'\n");
    const auto& d = r.image.segments.at(1).data;
    EXPECT_EQ(std::string(d.begin(), d.begin() + 6), std::string("a;b//c"));
    EXPECT_EQ(d.back(), ';');
}

TEST(AssemblerTest, ReportsErrorsWithLineNumbers) {
    auto r = assemble("_start:\n  NOP\n  FOO r1\n  ADD r1, r2\n  LI r1, 40000\n  JMP nulle_part\n");
    ASSERT_EQ(r.errors.size(), 1U);  // pass-1 errors stop before encoding (pass 2)
    EXPECT_EQ(r.errors[0].line, 3U);
    EXPECT_NE(r.errors[0].message.find("FOO"), std::string::npos);
    EXPECT_NE(r.errorReport("prog.pvxasm").find("prog.pvxasm:3:"), std::string::npos);

    auto r2 = assemble("_start:\n  ADD r1, r2\n  LI r1, 40000\n  JMP nulle_part\n  LD8 r1, r2\n");
    ASSERT_EQ(r2.errors.size(), 4U);
    EXPECT_EQ(r2.errors[0].line, 2U);
    EXPECT_NE(r2.errors[1].message.find("hors limites"), std::string::npos);
    EXPECT_NE(r2.errors[2].message.find("nulle_part"), std::string::npos);
    EXPECT_EQ(r2.errors[3].line, 5U);
}

TEST(AssemblerTest, RejectsInvalidPrograms) {
    EXPECT_NE(firstError("_start: HALT\n_start: HALT\n").find("plusieurs fois"), std::string::npos);
    EXPECT_NE(firstError(".data\n NOP\n").find(".data"), std::string::npos);
    EXPECT_NE(firstError(".data\n x: .byte 1\n").find("aucune instruction"), std::string::npos);
    EXPECT_NE(firstError("_start: ADD r1, r2, r16\n").find("registre"), std::string::npos);
    EXPECT_NE(firstError("_start: SHLI r1, r1, 64\n").find("hors limites"), std::string::npos);
    EXPECT_NE(firstError(".equ X, Y\n_start: HALT\n").find("indefini"), std::string::npos);
    EXPECT_NE(firstError(".equ FB_BASE, 1\n_start: HALT\n").find("deja"), std::string::npos);
    EXPECT_NE(firstError("_start: HALT\n.space _start\n").find("etiquette"), std::string::npos);
    EXPECT_NE(firstError(".org 0\n_start: HALT\n").find(".org"), std::string::npos);
    EXPECT_NE(firstError("_start: LI r1, 1/0\n").find("division par zero"), std::string::npos);
    EXPECT_NE(firstError("_start: BEQ r1, r1, 0x10002\n").find("alignee"), std::string::npos);
    EXPECT_NE(firstError(".entry absent\n_start: HALT\n").find("absent"), std::string::npos);
    EXPECT_NE(firstError("_start: LI r1, r2\n").find("registre"), std::string::npos);
    EXPECT_NE(firstError("_start: .byte 300\n").find("hors limites"), std::string::npos);
    EXPECT_NE(firstError("_start: AMOADD r1, r2, [r3+8]\n").find("deplacement"), std::string::npos);
}

TEST(AssemblerTest, DotIsCurrentAddress) {
    auto r = asmOk("_start:\n NOP\n JMP .\n");
    EXPECT_EQ(wordAt(r.image, 1), encodeJ(op::JMP, -1));
}
