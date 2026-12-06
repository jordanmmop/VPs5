#!/usr/bin/env python3
"""Generates src/gpu/rdna/RdnaOpcodes.inc: the RDNA 2 (gfx1030) instructions of the
project's subset with their encoding format and opcode numbers.

The opcode numbers are not typed by hand: each instruction is assembled with
llvm-mc (open-source AMDGPU backend of LLVM, built from AMD's public ISA
documentation) and the number is read back from the encoding it produces.
Usage: scripts/rdna-opcodes.py [llvm-mc]   (rerun when the subset changes)
"""
import os
import re
import subprocess
import sys
import tempfile

MC = sys.argv[1] if len(sys.argv) > 1 else "llvm-mc"
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

SOP2 = """s_add_u32 s_sub_u32 s_add_i32 s_sub_i32 s_addc_u32 s_subb_u32 s_min_i32 s_min_u32 s_max_i32 s_max_u32
s_cselect_b32 s_and_b32 s_or_b32 s_xor_b32 s_andn2_b32 s_orn2_b32 s_nand_b32 s_nor_b32 s_xnor_b32 s_lshl_b32
s_lshr_b32 s_ashr_i32 s_bfm_b32 s_mul_i32 s_bfe_u32 s_bfe_i32 s_mul_hi_u32 s_mul_hi_i32 s_absdiff_i32
s_lshl1_add_u32 s_lshl2_add_u32 s_lshl3_add_u32 s_lshl4_add_u32""".split()
SOP1 = """s_mov_b32 s_cmov_b32 s_not_b32 s_brev_b32 s_bcnt0_i32_b32 s_bcnt1_i32_b32 s_ff0_i32_b32 s_ff1_i32_b32
s_flbit_i32_b32 s_flbit_i32 s_sext_i32_i8 s_sext_i32_i16 s_bitset0_b32 s_bitset1_b32 s_abs_i32
s_and_saveexec_b32 s_or_saveexec_b32 s_xor_saveexec_b32 s_andn2_saveexec_b32 s_orn2_saveexec_b32
s_nand_saveexec_b32 s_nor_saveexec_b32 s_xnor_saveexec_b32 s_andn1_saveexec_b32 s_orn1_saveexec_b32
s_andn1_wrexec_b32 s_andn2_wrexec_b32 s_wqm_b32""".split()
SOPC = """s_cmp_eq_i32 s_cmp_lg_i32 s_cmp_gt_i32 s_cmp_ge_i32 s_cmp_lt_i32 s_cmp_le_i32 s_cmp_eq_u32 s_cmp_lg_u32
s_cmp_gt_u32 s_cmp_ge_u32 s_cmp_lt_u32 s_cmp_le_u32 s_bitcmp0_b32 s_bitcmp1_b32""".split()
SOPK = """s_movk_i32 s_cmovk_i32 s_cmpk_eq_i32 s_cmpk_lg_i32 s_cmpk_gt_i32 s_cmpk_ge_i32 s_cmpk_lt_i32 s_cmpk_le_i32
s_cmpk_eq_u32 s_cmpk_lg_u32 s_cmpk_gt_u32 s_cmpk_ge_u32 s_cmpk_lt_u32 s_cmpk_le_u32 s_addk_i32 s_mulk_i32""".split()
WAITK = "s_waitcnt_vscnt s_waitcnt_vmcnt s_waitcnt_expcnt s_waitcnt_lgkmcnt".split()  # SOPK, counters (v0.11)
SOPP = {"s_nop": "0", "s_endpgm": "", "s_branch": "1", "s_cbranch_scc0": "1", "s_cbranch_scc1": "1",
        "s_cbranch_vccz": "1", "s_cbranch_vccnz": "1", "s_cbranch_execz": "1", "s_cbranch_execnz": "1",
        "s_waitcnt": "0", "s_inst_prefetch": "0x1", "s_code_end": "", "s_clause": "0x1", "s_barrier": ""}
VOP1 = """v_nop v_mov_b32 v_readfirstlane_b32 v_cvt_i32_f32 v_cvt_u32_f32 v_cvt_f32_i32 v_cvt_f32_u32
v_cvt_f32_ubyte0 v_cvt_f32_ubyte1 v_cvt_f32_ubyte2 v_cvt_f32_ubyte3 v_trunc_f32 v_ceil_f32 v_rndne_f32
v_floor_f32 v_rcp_f32 v_rcp_iflag_f32 v_rsq_f32 v_sqrt_f32 v_not_b32 v_bfrev_b32 v_ffbh_u32 v_ffbl_b32
v_ffbh_i32""".split()
VOP2 = """v_cndmask_b32 v_add_f32 v_sub_f32 v_subrev_f32 v_mul_f32 v_mul_i32_i24 v_mul_hi_i32_i24 v_mul_u32_u24
v_mul_hi_u32_u24 v_min_f32 v_max_f32 v_min_i32 v_max_i32 v_min_u32 v_max_u32 v_lshrrev_b32 v_ashrrev_i32
v_lshlrev_b32 v_and_b32 v_or_b32 v_xor_b32 v_xnor_b32 v_fmac_f32 v_add_nc_u32 v_sub_nc_u32 v_subrev_nc_u32
v_add_co_ci_u32 v_sub_co_ci_u32 v_subrev_co_ci_u32 v_fmamk_f32 v_fmaak_f32""".split()
FCMP = "f lt eq le gt lg ge o u nge nlg ngt nle neq nlt tru".split()
ICMP = "f lt eq le gt ne ge t".split()
VOPC = ([f"v_cmp_{c}_f32" for c in FCMP] + ["v_cmp_class_f32"] + [f"v_cmp_{c}_i32" for c in ICMP] +
        [f"v_cmp_{c}_u32" for c in ICMP])
VOPC += [n.replace("v_cmp_", "v_cmpx_") for n in VOPC]
VOP3 = {  # VOP3-only instructions and their operand template
    "v_mad_u64_u32": "v[0:1], s4, v2, v3, v[4:5]", "v_mad_i64_i32": "v[0:1], s4, v2, v3, v[4:5]",
    "v_add_co_u32": "v1, s4, v2, v3", "v_sub_co_u32": "v1, s4, v2, v3", "v_subrev_co_u32": "v1, s4, v2, v3",
    "v_mul_lo_u32": "v1, v2, v3", "v_mul_hi_u32": "v1, v2, v3",
    "v_mul_hi_i32": "v1, v2, v3", "v_bcnt_u32_b32": "v1, v2, v3",
}
for m in """v_fma_f32 v_mad_u32_u24 v_mad_i32_i24 v_bfe_u32 v_bfe_i32 v_bfi_b32 v_alignbit_b32 v_min3_f32 v_min3_i32
v_min3_u32 v_max3_f32 v_max3_i32 v_max3_u32 v_med3_f32 v_med3_i32 v_med3_u32 v_lshl_add_u32 v_add_lshl_u32
v_add3_u32 v_lshl_or_b32 v_and_or_b32 v_or3_b32 v_xor3_b32""".split():
    VOP3[m] = "v1, v2, v3, v4"
VOP3.update({  # cross-lane operations (v0.11)
    "v_readlane_b32": "s1, v2, s3", "v_writelane_b32": "v1, s2, s3", "v_mbcnt_lo_u32_b32": "v1, s2, v3",
    "v_mbcnt_hi_u32_b32": "v1, s2, v3", "v_permlane16_b32": "v1, v2, s3, s4", "v_permlanex16_b32": "v1, v2, s3, s4",
})
MIMG = {"image_load": "v[4:7], v[8:9], s[12:19] dmask:0xf dim:SQ_RSRC_IMG_2D unorm",
        # v0.15: sampling (filter and addressing of the sampler descriptor), LOD from the quad, given, or 0
        "image_sample": "v[4:7], v[8:9], s[8:15], s[12:15] dmask:0xf dim:SQ_RSRC_IMG_2D",
        "image_sample_l": "v[4:7], v[8:10], s[8:15], s[12:15] dmask:0xf dim:SQ_RSRC_IMG_2D",
        "image_sample_lz": "v[4:7], v[8:9], s[8:15], s[12:15] dmask:0xf dim:SQ_RSRC_IMG_2D"}
# Memory of compute shaders (v0.11): scalar loads from a buffer, buffers, LDS.
SMEM = {"s_buffer_load_dword": "s1, s[8:11], 0x0", "s_buffer_load_dwordx2": "s[2:3], s[8:11], 0x0",
        "s_buffer_load_dwordx4": "s[4:7], s[8:11], 0x0", "s_buffer_load_dwordx8": "s[8:15], s[0:3], 0x0",
        "s_buffer_load_dwordx16": "s[16:31], s[0:3], 0x0"}
ATOMICS = "add sub smin umin smax umax and or xor".split()
# Graphics pipeline (v0.12): interpolation of the parameters, exports.
VINTRP = {"v_interp_p1_f32": "v1, v2, attr0.x", "v_interp_p2_f32": "v1, v2, attr0.x", "v_interp_mov_f32": "v1, p0, attr0.x"}
EXP = {"exp": "mrt0 v0, v1, v2, v3"}
MUBUF = {"buffer_load_dword": "v1, v0, s[0:3], 0 offen", "buffer_load_dwordx2": "v[1:2], v0, s[0:3], 0 offen",
         "buffer_load_dwordx3": "v[1:3], v0, s[0:3], 0 offen", "buffer_load_dwordx4": "v[1:4], v0, s[0:3], 0 offen",
         "buffer_store_dword": "v1, v0, s[0:3], 0 offen", "buffer_store_dwordx2": "v[1:2], v0, s[0:3], 0 offen",
         "buffer_store_dwordx3": "v[1:3], v0, s[0:3], 0 offen", "buffer_store_dwordx4": "v[1:4], v0, s[0:3], 0 offen",
         "buffer_gl0_inv": "", "buffer_gl1_inv": ""}
MUBUF.update({f"buffer_atomic_{a}": "v1, v0, s[0:3], 0 offen" for a in ATOMICS})
DS = {"ds_write_b32": "v1, v2", "ds_write_b64": "v1, v[2:3]", "ds_write2_b32": "v1, v2, v3", "ds_read_b32": "v1, v2",
      "ds_read_b64": "v[1:2], v2", "ds_read2_b32": "v[1:2], v3", "ds_bpermute_b32": "v1, v2, v3",
      "ds_swizzle_b32": "v1, v2"}
for a in "add sub min_i32 max_i32 min_u32 max_u32 and or xor".split():
    k = a if "_" in a else (a + "_u32" if a in ("add", "sub") else a + "_b32")
    DS[f"ds_{k}"] = "v1, v2"
    DS[f"ds_{k.replace('_', '_rtn_', 1)}"] = "v1, v2, v3"


def assemble(lines):
    """Encodings (list of 32-bit words, or None when llvm-mc refuses the line)."""
    with tempfile.NamedTemporaryFile("w", suffix=".s", delete=False) as f:
        f.write("\n".join(lines) + "\n")
        name = f.name
    out = subprocess.run([MC, "-arch=amdgcn", "-mcpu=gfx1030", "-show-encoding", name], capture_output=True,
                         text=True)
    os.unlink(name)
    bad = {int(m.group(1)) - 1 for m in re.finditer(r":(\d+):\d+: error", out.stderr)}
    encodings = iter(re.findall(r"encoding: \[([^\]]*)\]", out.stdout))
    result = []
    for i in range(len(lines)):
        if i in bad:
            result.append(None)
            continue
        b = [int(x, 16) for x in next(encodings).split(",")]
        result.append([b[k] | b[k + 1] << 8 | b[k + 2] << 16 | b[k + 3] << 24 for k in range(0, len(b), 4)])
    return result


def opcode(fmt, w):
    w0 = w[0]
    checks = {
        "SOP2": (w0 >> 30 == 2, (w0 >> 23) & 0x7F), "SOPK": (w0 >> 28 == 0xB, (w0 >> 23) & 0x1F),
        "SOP1": (w0 >> 23 == 0x17D, (w0 >> 8) & 0xFF), "SOPC": (w0 >> 23 == 0x17E, (w0 >> 16) & 0x7F),
        "SOPP": (w0 >> 23 == 0x17F, (w0 >> 16) & 0x7F), "VOP1": (w0 >> 25 == 0x3F, (w0 >> 9) & 0xFF),
        "VOPC": (w0 >> 25 == 0x3E, (w0 >> 17) & 0xFF), "VOP2": (w0 >> 31 == 0, (w0 >> 25) & 0x3F),
        "VOP3": (w0 >> 26 == 0x35, (w0 >> 16) & 0x3FF), "MIMG": (w0 >> 26 == 0x3C, (w0 >> 18) & 0x7F),
        "SMEM": (w0 >> 26 == 0x3D, (w0 >> 18) & 0xFF), "MUBUF": (w0 >> 26 == 0x38, (w0 >> 18) & 0x7F),
        "DS": (w0 >> 26 == 0x36, (w0 >> 18) & 0xFF),
        "VINTRP": (w0 >> 26 == 0x32, (w0 >> 16) & 3), "EXP": (w0 >> 26 == 0x3E, 0),
    }
    ok, op = checks[fmt]
    if not ok:
        raise SystemExit(f"encodage inattendu pour {fmt} : {w0:08X}")
    return op


def main():
    entries = []  # (format, mnemonic, opcode, e64 opcode or -1)
    def table(fmt, names, template, e64template=None, suffix=""):
        lines = [f"{n}{suffix} {template(n)}".strip() for n in names]
        enc = assemble(lines)
        e64 = assemble([f"{n}_e64 {e64template(n)}".strip() for n in names]) if e64template else [None] * len(names)
        for n, e, f in zip(names, enc, e64):
            if e is None:
                raise SystemExit(f"llvm-mc refuse : {n} {template(n)}")
            entries.append((fmt, n, opcode(fmt, e), opcode("VOP3", f) if f else -1))

    table("SOP2", SOP2, lambda n: "s1, s2, s3")
    table("SOP1", SOP1, lambda n: "s1, s2")
    table("SOPC", SOPC, lambda n: "s1, s2")
    table("SOPK", SOPK, lambda n: "s1, 0x1234")
    table("SOPK", WAITK, lambda n: "null, 0x0")
    table("SOPP", list(SOPP), lambda n: SOPP[n])
    def vop1(n):
        return "" if n == "v_nop" else ("s1, v2" if n == "v_readfirstlane_b32" else "v1, v2")
    table("VOP1", [n for n in VOP1 if n != "v_readfirstlane_b32"], vop1, vop1, "_e32")
    table("VOP1", ["v_readfirstlane_b32"], lambda n: "s1, v2")
    def vop2(n, e64):
        if n == "v_cndmask_b32":
            return "v1, v2, v3, s5" if e64 else "v1, v2, v3, vcc_lo"
        if "co_ci" in n:
            return "v1, s4, v2, v3, s5" if e64 else "v1, vcc_lo, v2, v3, vcc_lo"
        return "v1, v2, v3"
    plain = [n for n in VOP2 if n not in ("v_fmamk_f32", "v_fmaak_f32")]
    table("VOP2", plain, lambda n: vop2(n, False), lambda n: vop2(n, True), "_e32")
    table("VOP2", ["v_fmamk_f32"], lambda n: "v1, v2, 0x1234, v3")
    table("VOP2", ["v_fmaak_f32"], lambda n: "v1, v2, v3, 0x1234")
    table("VOPC", VOPC, lambda n: "v1, v2" if "cmpx" in n else "vcc_lo, v1, v2",
          lambda n: "v1, v2" if "cmpx" in n else "s4, v1, v2", "_e32")
    table("VOP3", list(VOP3), lambda n: VOP3[n])
    table("MIMG", list(MIMG), lambda n: MIMG[n])
    table("SMEM", list(SMEM), lambda n: SMEM[n])
    table("MUBUF", list(MUBUF), lambda n: MUBUF[n])
    table("DS", list(DS), lambda n: DS[n])
    table("VINTRP", list(VINTRP), lambda n: VINTRP[n])
    table("EXP", list(EXP), lambda n: EXP[n])

    # The _e32 suffix was part of the assembled mnemonic for VOP1 / VOP2 / VOPC: names are stored without it.
    out = [
        "// Generated by scripts/rdna-opcodes.py from llvm-mc encodings (gfx1030). Do not edit.",
        "// PS5V_RDNA_OP(format, symbol, mnemonic, opcode, opcode of the VOP3 (_e64) form or -1)",
    ]
    for fmt, n, op, e64 in entries:
        out.append(f'PS5V_RDNA_OP({fmt}, {n.upper()}, "{n}", 0x{op:03X}, {e64 if e64 < 0 else hex(e64)})')
    path = os.path.join(ROOT, "src", "gpu", "rdna", "RdnaOpcodes.inc")
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as f:
        f.write("\n".join(out) + "\n")
    print(f"{len(entries)} instructions -> {os.path.relpath(path, ROOT)}")


if __name__ == "__main__":
    main()
