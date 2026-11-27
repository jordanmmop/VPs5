#!/usr/bin/env python3
"""Generates tests/unit/X86DiffCases.inc: the instructions checked by the
differential test (interpreter vs the host CPU), encoded by llvm-mc.

Each case: Intel-syntax text, machine code, mask of the flags that are defined
after the instruction (the others are architecturally undefined), and the kind
of random inputs to use. Rerun after editing CASES (needs llvm-mc)."""
import pathlib, re, subprocess, sys

ALL = "kAll"            # CF PF AF ZF SF OF all defined (or unchanged)
LOGIC = "kLogic"        # AF undefined
SHIFTN = "kShiftN"      # AF and OF undefined (count may be > 1)
ROT = "kRot"            # OF undefined (count may be > 1)
MUL = "kMul"            # only CF and OF defined
NONE = "kNone"          # all undefined
CNT = "kCnt"            # CF and ZF defined (lzcnt/tzcnt)
ANDN = "kAndn"          # PF and AF undefined

# (text, flag mask, input kind)
CASES = [
    # --- integer arithmetic and logic
    ("add rax, rbx", ALL, "Int"), ("add eax, ebx", ALL, "Int"), ("add ax, bx", ALL, "Int"), ("add al, bl", ALL, "Int"),
    ("add ah, bl", ALL, "Int"), ("add rax, -5", ALL, "Int"), ("add rcx, 0x12345678", ALL, "Int"),
    ("adc rax, rbx", ALL, "Int"), ("adc ecx, edx", ALL, "Int"), ("adc dl, 0x7f", ALL, "Int"),
    ("sub rax, rbx", ALL, "Int"), ("sub ecx, edx", ALL, "Int"), ("sub bx, cx", ALL, "Int"),
    ("sbb rax, rbx", ALL, "Int"), ("sbb al, cl", ALL, "Int"), ("sbb edi, 1", ALL, "Int"),
    ("cmp rax, rbx", ALL, "Int"), ("cmp eax, -1", ALL, "Int"), ("cmp bl, dh", ALL, "Int"),
    ("and rax, rbx", LOGIC, "Int"), ("and eax, 0xff00", LOGIC, "Int"), ("or rcx, rdx", LOGIC, "Int"),
    ("or bl, 0x81", LOGIC, "Int"), ("xor rax, rbx", LOGIC, "Int"), ("xor al, bh", LOGIC, "Int"),
    ("xor edi, edi", LOGIC, "Int"), ("test rax, rbx", LOGIC, "Int"), ("test cl, 0x80", LOGIC, "Int"),
    ("inc rax", ALL, "Int"), ("inc ecx", ALL, "Int"), ("dec rbx", ALL, "Int"), ("dec dl", ALL, "Int"),
    ("neg rax", ALL, "Int"), ("neg ecx", ALL, "Int"), ("neg bh", ALL, "Int"), ("not rdx", ALL, "Int"),
    ("not bl", ALL, "Int"),
    # --- shifts and rotates
    ("shl rax, 1", LOGIC, "Int"), ("shl rax, cl", SHIFTN, "Int"), ("shl eax, 5", SHIFTN, "Int"),
    ("shr rax, cl", SHIFTN, "Int"), ("shr edx, 1", LOGIC, "Int"), ("shr rbx, 63", SHIFTN, "Int"),
    ("sar rax, cl", SHIFTN, "Int"), ("sar ebx, 3", SHIFTN, "Int"), ("sar al, 1", LOGIC, "Int"),
    ("sar rdx, 63", SHIFTN, "Int"), ("rol rax, cl", ROT, "Int"), ("ror ebx, cl", ROT, "Int"),
    ("rol al, 3", ROT, "Int"), ("ror rdx, 1", ALL, "Int"),
    # --- multiply / divide
    ("imul rax, rbx", MUL, "Int"), ("imul eax, ebx, 1000", MUL, "Int"), ("imul rcx, rdx, -7", MUL, "Int"),
    ("imul cx, bx", MUL, "Int"), ("imul rbx", MUL, "Int"), ("imul ecx", MUL, "Int"), ("mul rbx", MUL, "Int"),
    ("mul ecx", MUL, "Int"), ("mul bl", MUL, "Int"), ("div rbx", NONE, "DivU64"), ("div ebx", NONE, "DivU32"),
    ("idiv rbx", NONE, "DivS64"), ("idiv ebx", NONE, "DivS32"),
    # --- BMI1 / BMI2 / bit counting
    ("mulx rax, rcx, rbx", ALL, "Int"), ("mulx rcx, rcx, rbx", ALL, "Int"), ("mulx eax, edi, ebx", ALL, "Int"),
    ("shlx rax, rbx, rcx", ALL, "Int"), ("shrx eax, ebx, ecx", ALL, "Int"), ("sarx rax, rbx, rcx", ALL, "Int"),
    ("rorx rax, rbx, 13", ALL, "Int"), ("andn rax, rbx, rcx", ANDN, "Int"), ("popcnt rax, rbx", ALL, "Int"),
    ("lzcnt rax, rbx", CNT, "Int"), ("tzcnt ecx, edx", CNT, "Int"), ("lzcnt ax, bx", CNT, "Int"),
    # --- moves, extensions, conditions
    ("movzx eax, bl", ALL, "Int"), ("movzx rax, bx", ALL, "Int"), ("movsx rax, bl", ALL, "Int"),
    ("movsx eax, bh", ALL, "Int"), ("movsxd rax, ebx", ALL, "Int"), ("mov eax, ebx", ALL, "Int"),
    ("mov ax, bx", ALL, "Int"), ("mov al, bh", ALL, "Int"), ("mov rax, -2", ALL, "Int"),
    ("movabs rbx, 0x123456789abcdef0", ALL, "Int"), ("lea rax, [rbx + 4*rcx + 0x10]", ALL, "Int"),
    ("lea eax, [rbx + rcx]", ALL, "Int"), ("xchg rax, rbx", ALL, "Int"), ("xchg ecx, edx", ALL, "Int"),
    ("cbw", ALL, "Int"), ("cwde", ALL, "Int"), ("cdqe", ALL, "Int"), ("cwd", ALL, "Int"), ("cdq", ALL, "Int"),
    ("cqo", ALL, "Int"), ("cmove rax, rbx", ALL, "Int"), ("cmovl ecx, edx", ALL, "Int"),
    ("cmova rax, rdx", ALL, "Int"), ("cmovs eax, ebx", ALL, "Int"), ("cmovno rbx, rcx", ALL, "Int"),
    ("cmovp edi, eax", ALL, "Int"), ("seto al", ALL, "Int"), ("setb bl", ALL, "Int"), ("sete cl", ALL, "Int"),
    ("setbe dl", ALL, "Int"), ("sets ah", ALL, "Int"), ("setp al", ALL, "Int"), ("setl bl", ALL, "Int"),
    ("setle cl", ALL, "Int"), ("setg dl", ALL, "Int"), ("setnp al", ALL, "Int"), ("setae bh", ALL, "Int"),
    ("setge al", ALL, "Int"),
    # --- memory operands ([rsi] points to a 64-byte buffer)
    ("add qword ptr [rsi], rax", ALL, "Int"), ("add rax, qword ptr [rsi + 8]", ALL, "Int"),
    ("mov dword ptr [rsi + 4], ebx", ALL, "Int"), ("movzx eax, byte ptr [rsi + 3]", ALL, "Int"),
    ("sub byte ptr [rsi], 1", ALL, "Int"), ("xchg qword ptr [rsi + 16], rcx", ALL, "Int"),
    ("neg qword ptr [rsi]", ALL, "Int"), ("inc dword ptr [rsi + 8]", ALL, "Int"),
    ("shl qword ptr [rsi], cl", SHIFTN, "Int"), ("imul rax, qword ptr [rsi]", MUL, "Int"),
    ("cmp word ptr [rsi + 2], 0x1234", ALL, "Int"), ("test byte ptr [rsi + 5], bl", LOGIC, "Int"),
    # --- AVX / AVX2 moves and logic
    ("vmovdqu ymm0, ymmword ptr [rsi]", ALL, "Int"), ("vmovdqu ymmword ptr [rsi], ymm1", ALL, "Int"),
    ("vmovaps xmm0, xmmword ptr [rsi + 16]", ALL, "Int"), ("vmovaps ymmword ptr [rsi + 32], ymm2", ALL, "Int"),
    ("vmovups ymm2, ymm1", ALL, "Int"), ("vmovaps xmm0, xmm1", ALL, "Int"), ("vmovdqa xmm3, xmm2", ALL, "Int"),
    ("vmovss xmm0, dword ptr [rsi]", ALL, "Float"), ("vmovss dword ptr [rsi + 4], xmm1", ALL, "Float"),
    ("vmovss xmm0, xmm1, xmm2", ALL, "Float"), ("vmovsd xmm0, qword ptr [rsi]", ALL, "Double"),
    ("vmovsd xmm0, xmm1, xmm2", ALL, "Double"), ("vmovd xmm0, eax", ALL, "Int"), ("vmovd ebx, xmm1", ALL, "Int"),
    ("vmovq xmm0, rax", ALL, "Int"), ("vmovq rbx, xmm1", ALL, "Int"), ("vmovq xmm0, xmm1", ALL, "Int"),
    ("vmovd xmm2, dword ptr [rsi + 8]", ALL, "Int"), ("vzeroupper", ALL, "Int"),
    ("vpxor ymm0, ymm1, ymm2", ALL, "Int"), ("vpand xmm0, xmm1, xmm2", ALL, "Int"),
    ("vpandn ymm0, ymm1, ymm2", ALL, "Int"), ("vpor ymm0, ymm1, ymmword ptr [rsi]", ALL, "Int"),
    ("vxorps ymm0, ymm1, ymm2", ALL, "Int"), ("vandps xmm0, xmm1, xmm2", ALL, "Int"),
    ("vandnpd ymm0, ymm1, ymm2", ALL, "Int"), ("vorps xmm3, xmm1, xmm2", ALL, "Int"),
    # --- AVX2 integer lanes
    ("vpaddb ymm0, ymm1, ymm2", ALL, "Int"), ("vpaddw ymm0, ymm1, ymm2", ALL, "Int"),
    ("vpaddd xmm0, xmm1, xmm2", ALL, "Int"), ("vpaddq ymm0, ymm1, ymm2", ALL, "Int"),
    ("vpsubb ymm0, ymm1, ymm2", ALL, "Int"), ("vpsubw xmm0, xmm1, xmm2", ALL, "Int"),
    ("vpsubd ymm0, ymm1, ymm2", ALL, "Int"), ("vpsubq ymm0, ymm1, ymm2", ALL, "Int"),
    ("vpmullw ymm0, ymm1, ymm2", ALL, "Int"), ("vpmulhuw ymm0, ymm1, ymm2", ALL, "Int"),
    ("vpmulhw xmm0, xmm1, xmm2", ALL, "Int"), ("vpmulld ymm0, ymm1, ymm2", ALL, "Int"),
    ("vpsllw ymm0, ymm1, 3", ALL, "Int"), ("vpslld ymm0, ymm1, 31", ALL, "Int"),
    ("vpsllq xmm0, xmm1, 40", ALL, "Int"), ("vpsrlw ymm0, ymm1, 17", ALL, "Int"),
    ("vpsrld ymm0, ymm1, 7", ALL, "Int"), ("vpsrlq ymm0, ymm1, 63", ALL, "Int"),
    ("vpsraw ymm0, ymm1, 20", ALL, "Int"), ("vpsrad xmm0, xmm1, 5", ALL, "Int"),
    ("vpsllq ymm0, ymm1, xmm2", ALL, "Int"), ("vpsrlw xmm0, xmm1, xmm2", ALL, "Int"),
    ("vpsrad ymm0, ymm1, xmm2", ALL, "Int"),
    ("vpmovzxbw ymm0, xmm1", ALL, "Int"), ("vpmovzxbd ymm0, xmm1", ALL, "Int"), ("vpmovzxbq ymm0, xmm1", ALL, "Int"),
    ("vpmovzxwd ymm0, xmm1", ALL, "Int"), ("vpmovzxwq xmm0, xmm1", ALL, "Int"), ("vpmovzxdq ymm0, xmm1", ALL, "Int"),
    ("vpmovsxbw ymm0, xmm1", ALL, "Int"), ("vpmovsxbd xmm0, xmm1", ALL, "Int"), ("vpmovsxbq ymm0, xmm1", ALL, "Int"),
    ("vpmovsxwd ymm0, xmm1", ALL, "Int"), ("vpmovsxwq ymm0, xmm1", ALL, "Int"), ("vpmovsxdq ymm0, xmm1", ALL, "Int"),
    ("vpmovzxwd ymm0, xmmword ptr [rsi]", ALL, "Int"),
    # --- floating point
    ("vaddps ymm0, ymm1, ymm2", ALL, "Float"), ("vsubps ymm0, ymm1, ymm2", ALL, "Float"),
    ("vmulps xmm0, xmm1, xmm2", ALL, "Float"), ("vdivps ymm0, ymm1, ymm2", ALL, "Float"),
    ("vaddpd ymm0, ymm1, ymm2", ALL, "Double"), ("vsubpd xmm0, xmm1, xmm2", ALL, "Double"),
    ("vmulpd ymm0, ymm1, ymm2", ALL, "Double"), ("vdivpd ymm0, ymm1, ymm2", ALL, "Double"),
    ("vaddss xmm0, xmm1, xmm2", ALL, "Float"), ("vsubss xmm0, xmm1, xmm2", ALL, "Float"),
    ("vmulss xmm0, xmm1, xmm2", ALL, "Float"), ("vdivss xmm0, xmm1, xmm2", ALL, "Float"),
    ("vaddsd xmm0, xmm1, xmm2", ALL, "Double"), ("vsubsd xmm0, xmm1, xmm2", ALL, "Double"),
    ("vmulsd xmm0, xmm1, xmm2", ALL, "Double"), ("vdivsd xmm0, xmm1, xmm2", ALL, "Double"),
    ("vaddss xmm0, xmm1, dword ptr [rsi]", ALL, "Float"), ("vmulps ymm0, ymm1, ymmword ptr [rsi]", ALL, "Float"),
    ("vfmadd132ps ymm0, ymm1, ymm2", ALL, "Float"), ("vfmadd213ps ymm0, ymm1, ymm2", ALL, "Float"),
    ("vfmadd231ps ymm0, ymm1, ymm2", ALL, "Float"), ("vfmadd231ps xmm0, xmm1, xmm2", ALL, "Float"),
    ("vfmadd231pd ymm0, ymm1, ymm2", ALL, "Double"), ("vfmadd132pd xmm0, xmm1, xmm2", ALL, "Double"),
    ("vfmadd213pd ymm0, ymm1, ymm2", ALL, "Double"), ("vfmadd231ss xmm0, xmm1, xmm2", ALL, "Float"),
    ("vfmadd132ss xmm0, xmm1, xmm2", ALL, "Float"), ("vfmadd213sd xmm0, xmm1, xmm2", ALL, "Double"),
    ("vfmadd231sd xmm0, xmm1, xmm2", ALL, "Double"), ("vfmadd231ps ymm0, ymm1, ymmword ptr [rsi]", ALL, "Float"),
    ("vbroadcastss ymm0, xmm1", ALL, "Float"), ("vbroadcastss xmm0, dword ptr [rsi]", ALL, "Float"),
    ("vbroadcastsd ymm0, xmm1", ALL, "Double"), ("vpbroadcastb ymm0, xmm1", ALL, "Int"),
    ("vpbroadcastw xmm0, xmm1", ALL, "Int"), ("vpbroadcastd ymm0, xmm1", ALL, "Int"),
    ("vpbroadcastq ymm0, xmm1", ALL, "Int"), ("vpbroadcastb ymm0, byte ptr [rsi]", ALL, "Int"),
    ("vshufps ymm0, ymm1, ymm2, 0x1b", ALL, "Float"), ("vshufps xmm0, xmm1, xmm2, 0xc4", ALL, "Float"),
    ("vshufpd ymm0, ymm1, ymm2, 5", ALL, "Double"), ("vshufpd xmm0, xmm1, xmm2, 2", ALL, "Double"),
    ("vpshufd ymm0, ymm1, 0x4e", ALL, "Int"), ("vpshufd xmm0, xmm1, 0x93", ALL, "Int"),
    ("vmovshdup ymm0, ymm1", ALL, "Float"), ("vmovsldup xmm0, xmm1", ALL, "Float"),
    ("vextractf128 xmm0, ymm1, 1", ALL, "Int"), ("vextracti128 xmm0, ymm1, 0", ALL, "Int"),
    ("vextractf128 xmmword ptr [rsi], ymm1, 1", ALL, "Int"), ("vinsertf128 ymm0, ymm1, xmm2, 1", ALL, "Int"),
    ("vinserti128 ymm0, ymm1, xmm2, 0", ALL, "Int"),
    ("vcvttss2si eax, xmm1", ALL, "Float"), ("vcvttss2si rax, xmm1", ALL, "Float"),
    ("vcvttsd2si eax, xmm1", ALL, "Double"), ("vcvttsd2si rax, xmm1", ALL, "Double"),
    ("vcvtsi2ss xmm0, xmm1, eax", ALL, "Float"), ("vcvtsi2ss xmm0, xmm1, rax", ALL, "Float"),
    ("vcvtsi2sd xmm0, xmm1, rbx", ALL, "Double"), ("vcvtdq2ps ymm0, ymm1", ALL, "Int"),
    ("vcvttps2dq ymm0, ymm1", ALL, "Float"),
    ("vucomiss xmm0, xmm1", ALL, "FloatNaN"), ("vcomisd xmm0, xmm1", ALL, "DoubleNaN"),
    ("vucomisd xmm0, qword ptr [rsi]", ALL, "DoubleNaN"), ("vcomiss xmm0, xmm1", ALL, "FloatNaN"),
    ("vucomisd xmm0, xmm1", ALL, "DoubleNaN"),
    # --- remaining forms of the subset
    ("vmovupd ymm0, ymmword ptr [rsi]", ALL, "Double"), ("vmovapd xmm1, xmm2", ALL, "Double"),
    ("vmovdqa ymm0, ymmword ptr [rsi]", ALL, "Int"), ("vandpd ymm0, ymm1, ymm2", ALL, "Int"),
    ("vorpd xmm0, xmm1, xmm2", ALL, "Int"), ("vxorpd ymm0, ymm1, ymm2", ALL, "Int"),
    ("vmovsd qword ptr [rsi + 8], xmm1", ALL, "Double"), ("vmovq xmm0, qword ptr [rsi]", ALL, "Int"),
    ("vmovq qword ptr [rsi], xmm1", ALL, "Int"), ("vmovd dword ptr [rsi], xmm1", ALL, "Int"),
    ("vpbroadcastw ymm0, word ptr [rsi]", ALL, "Int"), ("vbroadcastsd ymm0, qword ptr [rsi]", ALL, "Double"),
    ("vcvttss2si eax, dword ptr [rsi]", ALL, "Float"), ("vinserti128 ymm0, ymm1, xmmword ptr [rsi], 1", ALL, "Int"),
    ("vpshufd xmm0, xmmword ptr [rsi], 0x1b", ALL, "Int"), ("vsubps ymm0, ymm1, ymmword ptr [rsi]", ALL, "Float"),
    ("nop dword ptr [rax]", ALL, "Int"), ("nop word ptr [rax + rax]", ALL, "Int"), ("endbr64", ALL, "Int"),
    ("pause", ALL, "Int"), ("xchg ax, bx", ALL, "Int"), ("imul ax, bx, 3", MUL, "Int"),
    ("adc qword ptr [rsi + 8], rbx", ALL, "Int"), ("sbb ecx, dword ptr [rsi]", ALL, "Int"),
    ("cmovbe rax, qword ptr [rsi]", ALL, "Int"), ("setne byte ptr [rsi + 7]", ALL, "Int"),
    ("ror word ptr [rsi], cl", ROT, "Int"), ("mul qword ptr [rsi]", MUL, "Int"),
    ("vandnps ymm0, ymm1, ymm2", ALL, "Int"), ("vfmadd132sd xmm0, xmm1, xmm2", ALL, "Double"),
    ("vfmadd213ss xmm0, xmm1, xmm2", ALL, "Float"),
]
# --- v0.5: atomics (single-thread semantics here; atomicity is tested by multi-threaded programs)
CASES += [
    ("lock add qword ptr [rsi], rax", ALL, "Int"), ("lock adc dword ptr [rsi + 4], ebx", ALL, "Int"),
    ("lock sub word ptr [rsi + 2], cx", ALL, "Int"), ("lock sbb byte ptr [rsi + 1], dl", ALL, "Int"),
    ("lock and qword ptr [rsi + 8], rbx", LOGIC, "Int"), ("lock or dword ptr [rsi], 0x10", LOGIC, "Int"),
    ("lock xor qword ptr [rsi], rdx", LOGIC, "Int"), ("lock inc qword ptr [rsi]", ALL, "Int"),
    ("lock dec dword ptr [rsi + 8]", ALL, "Int"), ("lock neg qword ptr [rsi + 16]", ALL, "Int"),
    ("lock not word ptr [rsi]", ALL, "Int"), ("lock xadd qword ptr [rsi], rax", ALL, "Int"),
    ("lock xadd dword ptr [rsi + 4], ecx", ALL, "Int"), ("xadd rax, rbx", ALL, "Int"), ("xadd ecx, edx", ALL, "Int"),
    ("xadd byte ptr [rsi], bl", ALL, "Int"), ("lock cmpxchg qword ptr [rsi], rbx", ALL, "CmpXchgMem"),
    ("lock cmpxchg dword ptr [rsi], ecx", ALL, "CmpXchgMem"), ("lock cmpxchg word ptr [rsi], bx", ALL, "CmpXchgMem"),
    ("lock cmpxchg byte ptr [rsi], dl", ALL, "CmpXchgMem"), ("cmpxchg qword ptr [rsi], rbx", ALL, "CmpXchgMem"),
    ("cmpxchg ecx, edx", ALL, "CmpXchgReg"), ("cmpxchg rcx, rbx", ALL, "CmpXchgReg"),
    ("xchg qword ptr [rsi], rax", ALL, "Int"), ("xchg ebx, dword ptr [rsi + 4]", ALL, "Int"),
    ("xchg byte ptr [rsi], cl", ALL, "Int"), ("mfence", ALL, "Int"), ("lfence", ALL, "Int"), ("sfence", ALL, "Int"),
]
# --- v0.5: instructions required by the compiled test programs (heap.c ...)
CASES += [
    ("vpunpcklqdq xmm0, xmm1, xmm2", ALL, "Int"), ("vpunpcklqdq ymm0, ymm1, ymm2", ALL, "Int"),
    ("vpunpcklqdq xmm0, xmm1, xmmword ptr [rsi]", ALL, "Int"),
    ("vpcmpeqd ymm1, ymm1, ymm1", ALL, "Int"), ("vpcmpeqd ymm0, ymm1, ymm2", ALL, "Int"),
    ("vpcmpeqd xmm0, xmm1, xmmword ptr [rsi]", ALL, "Int"),
    ("vpcmpeqq ymm0, ymm1, ymm2", ALL, "Int"), ("vpcmpeqq ymm0, ymm0, ymmword ptr [rsi]", ALL, "Int"),
    ("vpcmpeqq xmm3, xmm1, xmm1", ALL, "Int"),
]
# --- v0.7: instructions required by tests/x86/src/vector.c
CASES += [
    ("vpmuludq ymm0, ymm1, ymm2", ALL, "Int"), ("vpmuludq xmm0, xmm1, xmm2", ALL, "Int"),
    ("vpmuludq ymm0, ymm1, ymmword ptr [rsi]", ALL, "Int"),
    ("vpermq ymm0, ymm1, 0x1b", ALL, "Int"), ("vpermq ymm2, ymm2, 0xd8", ALL, "Int"),
    ("vpermq ymm0, ymmword ptr [rsi], 0x4e", ALL, "Int"),
    ("vpblendd ymm0, ymm1, ymm2, 0xa5", ALL, "Int"), ("vpblendd xmm0, xmm1, xmm2, 0x3", ALL, "Int"),
    ("vpblendd ymm0, ymm1, ymmword ptr [rsi], 0x3c", ALL, "Int"),
    ("vpcmpgtq ymm0, ymm1, ymm2", ALL, "Int"), ("vpcmpgtq xmm0, xmm1, xmm2", ALL, "Int"),
    ("vpcmpgtq ymm0, ymm1, ymmword ptr [rsi]", ALL, "Int"), ("vpcmpgtq ymm3, ymm1, ymm1", ALL, "Int"),
    ("vblendvps ymm0, ymm1, ymm2, ymm3", ALL, "Float"), ("vblendvps xmm0, xmm1, xmm2, xmm3", ALL, "Float"),
    ("vblendvps ymm0, ymm1, ymmword ptr [rsi], ymm2", ALL, "Float"),
    ("vcvtdq2pd ymm0, xmm1", ALL, "Int"), ("vcvtdq2pd xmm0, xmm1", ALL, "Int"),
    ("vcvtdq2pd ymm0, xmmword ptr [rsi]", ALL, "Int"), ("vcvtdq2pd xmm2, qword ptr [rsi + 8]", ALL, "Int"),
    ("vpackssdw ymm0, ymm1, ymm2", ALL, "Int"), ("vpackssdw xmm0, xmm1, xmm2", ALL, "Int"),
    ("vpackssdw ymm0, ymm1, ymmword ptr [rsi]", ALL, "Int"),
    ("vpextrd eax, xmm1, 2", ALL, "Int"), ("vpextrd ebx, xmm2, 0", ALL, "Int"),
    ("vpextrd dword ptr [rsi + 4], xmm1, 3", ALL, "Int"),
]
CONDITIONS = ["o", "no", "b", "ae", "e", "ne", "be", "a", "s", "ns", "p", "np", "l", "ge", "le", "g"]
CASES += [(f"set{c} al", ALL, "Int") for c in CONDITIONS]
CASES += [(f"cmov{c} rax, rbx", ALL, "Int") for c in CONDITIONS]

# Conditional branches, as "jcc +4 ; or rdi, 1": bit 0 of RDI tells whether the
# branch was taken (raw bytes: 70+cc rel8, 48 83 CF 01).
RAW = [(f"j{c} +4 ; or rdi, 1", [0x70 + i, 0x04, 0x48, 0x83, 0xCF, 0x01], LOGIC, "Int")
       for i, c in enumerate(CONDITIONS)]

def main():
    out = pathlib.Path(__file__).resolve().parent.parent / "tests" / "unit" / "X86DiffCases.inc"
    src = "\n".join(t for t, _, _ in CASES) + "\n"
    enc = subprocess.run(["llvm-mc", "-triple=x86_64", "-mattr=+avx2,+fma,+bmi,+bmi2,+lzcnt,+popcnt",
                          "-x86-asm-syntax=intel", "-show-encoding"],
                         input=src, capture_output=True, text=True, check=True).stdout
    encodings = re.findall(r"encoding: \[([^\]]*)\]", enc)
    if len(encodings) != len(CASES):
        sys.exit(f"llvm-mc a encode {len(encodings)} instructions sur {len(CASES)}")
    version = subprocess.run(["llvm-mc", "--version"], capture_output=True, text=True).stdout
    version = re.search(r"version ([0-9.]+)", version).group(1)
    lines = [f"// Generated by scripts/gen-x86-diff-cases.py (llvm-mc {version}) - do not edit.",
             f"// {len(CASES) + len(RAW)} cases."]
    for (text, mask, kind), e in zip(CASES, encodings):
        b = [x.strip() for x in e.split(",") if x.strip()]
        lines.append(f'{{"{text}", {{{", ".join(b)}}}, {len(b)}, {mask}, InputKind::{kind}}},')
    for text, raw, mask, kind in RAW:
        b = [f"0x{x:02x}" for x in raw]
        lines.append(f'{{"{text}", {{{", ".join(b)}}}, {len(b)}, {mask}, InputKind::{kind}}},')
    out.write_text("\n".join(lines) + "\n")
    print(f"{len(CASES) + len(RAW)} cas ecrits dans {out}")

if __name__ == "__main__":
    main()
