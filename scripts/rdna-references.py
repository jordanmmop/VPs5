#!/usr/bin/env python3
"""Builds the RDNA 2 (gfx1030) reference files of the project with the open-source
LLVM tools (llc, llvm-mc, llvm-objdump), so that building and testing PS5 Virtual
does not need them:

  tests/rdna/isa-subset.s          every instruction of the subset with varied operands
  tests/rdna/bin/<name>.bin        machine code (.text of the function / of the listing)
  tests/rdna/expected/<name>.txt   llvm-objdump listing (decoder reference)
  tests/rdna/bin/<name>.info       kind, float mode, LDS size and group size (.AMDGPU.config, source)
  tests/rdna/refused.s / .bin      instructions outside the subset (explicit refusal test)
  tests/x86/src/rdna_shaders.h     the project's shaders as arrays for the x86-64 test program

The shaders (tests/rdna/*.ll) are written for the project in LLVM IR and compiled
by the AMDGPU backend of LLVM for gfx1030: they are not PS5 shaders.
Usage: scripts/rdna-references.py   (LLVM 18 was used for the committed files)
"""
import os
import re
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
RDNA = os.path.join(ROOT, "tests", "rdna")
LLC = os.environ.get("LLC", "llc")
MC = os.environ.get("LLVM_MC", "llvm-mc")
OBJDUMP = os.environ.get("OBJDUMP", "llvm-objdump")
READELF = os.environ.get("READELF", "llvm-readelf")
TARGET = ["-march=amdgcn", "-mcpu=gfx1030"]      # llc
# Compute shaders (v0.11): LLVM's SDWA peephole pass is off, so that it does not produce SDWA (sub-dword
# selection, outside the subset). Not for the pixel shaders of v0.10, whose code stays as committed.
COMPUTE = ["-amdgpu-sdwa-peephole=0"]
MC_TARGET = ["-arch=amdgcn", "-mcpu=gfx1030"]    # llvm-mc


def run(cmd, **kw):
    r = subprocess.run(cmd, capture_output=True, text=True, **kw)
    if r.returncode != 0:
        raise SystemExit(f"{' '.join(cmd)} :\n{r.stderr}")
    return r.stdout


def opcodes():
    table = []
    for line in open(os.path.join(ROOT, "src", "gpu", "rdna", "RdnaOpcodes.inc")):
        m = re.match(r'PS5V_RDNA_OP\((\w+), \w+, "(\w+)", (0x[0-9A-F]+), (-?[0-9a-fx]+)\)', line)
        if m:
            table.append((m.group(1), m.group(2), int(m.group(4), 0) >= 0))
    return table


def subset_lines():
    """Many operand forms per instruction; llvm-mc decides which are legal."""
    lines = []
    ssrc = ["s1", "s105", "vcc_lo", "vcc_hi", "exec_lo", "m0", "0", "64", "-1", "-16", "0.5", "-4.0", "0x12345678"]
    vsrc = ["v1", "v255", "s2", "vcc_lo", "exec_lo", "m0", "0", "-7", "1.0", "0.15915494", "0x3f000001"]
    for fmt, n, e64 in opcodes():
        if fmt == "SOP2":
            for a, b in [("s1", "s2"), ("7", "-3"), ("vcc_lo", "exec_lo"), ("0x12345678", "s3"), ("s4", "0xffff0000"),
                         ("m0", "1.0")]:
                lines.append(f"{n} s0, {a}, {b}")
            lines.append(f"{n} s105, s104, s103")
            lines.append(f"{n} vcc_lo, s1, s2")
            lines.append(f"{n} exec_lo, exec_lo, s2")
        elif fmt == "SOP1":
            for a in ssrc:
                lines.append(f"{n} s7, {a}")
            lines.append(f"{n} exec_lo, s3")
        elif fmt == "SOPC":
            for a, b in [("s1", "s2"), ("0", "s3"), ("s4", "64"), ("vcc_lo", "0x1234567"), ("-5", "exec_lo")]:
                lines.append(f"{n} {a}, {b}")
        elif fmt == "SOPK":
            if n.startswith("s_waitcnt_"):
                lines += [f"{n} null, 0x0", f"{n} null, 0x3f", f"{n} s5, 0x0", f"{n} vcc_lo, 0x12"]
                continue
            for k in ["0", "0x1234", "0x8000", "0xffff"]:
                lines.append(f"{n} s9, {k}")
        elif fmt == "SOPP":
            arg = {"s_nop": ["0", "7"], "s_endpgm": [""], "s_code_end": [""], "s_inst_prefetch": ["0x1", "0x2"],
                   "s_clause": ["0x1", "0x3f"], "s_barrier": [""],
                   "s_waitcnt": ["0", "vmcnt(0)", "lgkmcnt(0)", "vmcnt(0) lgkmcnt(0)", "expcnt(0)",
                                 "vmcnt(3) expcnt(2) lgkmcnt(1)", "vmcnt(63)", "lgkmcnt(63)"]}.get(n, ["0", "5", "65535",
                                                                                                       "32768"])
            for a in arg:
                lines.append(f"{n} {a}".strip())
        elif fmt == "VOP1":
            if n == "v_nop":
                lines += ["v_nop", "v_nop_e64"]
                continue
            if n == "v_readfirstlane_b32":
                lines += ["v_readfirstlane_b32 s4, v7", "v_readfirstlane_b32 vcc_lo, v255", "v_readfirstlane_b32 s9, s3"]
                continue
            for a in vsrc:
                lines.append(f"{n}_e32 v3, {a}")
            for a in ["v1", "s2", "-v1", "|v2|", "-|v3|", "0.5", "0x40490fdb"]:
                lines.append(f"{n}_e64 v4, {a}")
            lines += [f"{n}_e64 v5, v6 clamp", f"{n}_e64 v5, v6 mul:2", f"{n}_e64 v5, v6 mul:4", f"{n}_e64 v5, v6 div:2",
                      f"{n}_e64 v5, -v6 clamp mul:2"]
            for k, ctrl in enumerate(dpp_controls(n)):
                src = ["v6", "-v6", "|v7|", "-|v8|"][k % 4] if n.endswith("_f32") else "v6"
                lines.append(f"{n}_dpp v5, {src} {ctrl}")
        elif fmt == "VOP2":
            if n in ("v_fmamk_f32", "v_fmaak_f32"):
                k = "0x40490fdb"
                lines += [f"{n} v1, v2, {k}, v3" if n == "v_fmamk_f32" else f"{n} v1, v2, v3, {k}",
                          f"{n} v1, s2, {k}, v3" if n == "v_fmamk_f32" else f"{n} v1, s2, v3, {k}",
                          f"{n} v1, 1.0, {k}, v3" if n == "v_fmamk_f32" else f"{n} v1, -2.0, v3, {k}"]
                continue
            tail = ", vcc_lo" if n == "v_cndmask_b32" or "co_ci" in n else ""
            mid = "vcc_lo, " if "co_ci" in n else ""
            for a in vsrc:
                lines.append(f"{n}_e32 v3, {mid}{a}, v4{tail}")
            if e64:
                t64 = ", s6" if n == "v_cndmask_b32" or "co_ci" in n else ""
                m64 = "s7, " if "co_ci" in n else ""
                for a, b in [("v1", "v2"), ("s1", "v2"), ("v1", "s2"), ("s1", "s2"), ("-v1", "|v2|"), ("-|v1|", "-v2"),
                             ("0.5", "v2"), ("v1", "-4.0"), ("0x3fc00000", "v2"), ("v1", "64")]:
                    lines.append(f"{n}_e64 v8, {m64}{a}, {b}{t64}")
                lines += [f"{n}_e64 v8, {m64}v1, v2{t64} clamp", f"{n}_e64 v8, {m64}v1, v2{t64} mul:2",
                          f"{n}_e64 v8, {m64}v1, v2{t64} clamp div:2"]
                if n == "v_cndmask_b32":
                    lines += ["v_cndmask_b32_e64 v8, v1, v2, vcc_lo", "v_cndmask_b32_e64 v8, 0, -1, s[2:3]"]
            for k, ctrl in enumerate(dpp_controls(n)):
                a, b = [("v1", "v2"), ("-v1", "|v2|"), ("|v1|", "-v2"), ("-|v1|", "v2")][k % 4] if n.endswith("_f32") else ("v1", "v2")
                lines.append(f"{n}_dpp v8, {mid}{a}, {b}{tail} {ctrl}")
        elif fmt == "VOPC":
            x = "cmpx" in n
            for a in vsrc:
                lines.append(f"{n}_e32 {'' if x else 'vcc_lo, '}{a}, v9")
            d = "" if x else "s10, "
            for a, b in [("v1", "v2"), ("s1", "v2"), ("v1", "s2"), ("-v1", "|v2|"), ("0.5", "v2"), ("v1", "0x260"),
                         ("v1", "1.0"), ("-|v1|", "-|v2|")]:
                lines.append(f"{n}_e64 {d}{a}, {b}")
            if not x:
                lines += [f"{n}_e64 vcc_lo, v1, v2", f"{n}_e64 exec_lo, v1, v2", f"{n}_e64 null, v1, v2"]
        elif fmt == "VOP3":
            if n == "v_readlane_b32":
                lines += ["v_readlane_b32 s0, v2, 15", "v_readlane_b32 s7, v255, s3", "v_readlane_b32 vcc_lo, v1, 31",
                          "v_readlane_b32 s1, v2, m0", "v_readlane_b32 s105, v0, 0"]
            elif n == "v_writelane_b32":
                lines += ["v_writelane_b32 v1, s2, 5", "v_writelane_b32 v1, 7, s3", "v_writelane_b32 v255, -1, 31",
                          "v_writelane_b32 v3, vcc_lo, m0"]
            elif n in ("v_mbcnt_lo_u32_b32", "v_mbcnt_hi_u32_b32"):
                lines += [f"{n} v2, vcc_lo, 0", f"{n} v2, -1, v3", f"{n} v2, s4, v3", f"{n} v7, v1, 5",
                          f"{n} v7, exec_lo, s9", f"{n} v7, 0x12345678, v1"]
            elif n in ("v_permlane16_b32", "v_permlanex16_b32"):
                lines += [f"{n} v5, v2, -1, -1", f"{n} v5, v2, s1, s2", f"{n} v5, v2, s1, s2 op_sel:[1,0]",
                          f"{n} v5, v2, s1, s2 op_sel:[0,1]", f"{n} v5, v2, s1, s2 op_sel:[1,1]",
                          f"{n} v5, v2, 0x76543210, s2", f"{n} v9, v255, 0, vcc_lo", f"{n} v5, v2, m0, 0xfedcba98"]
            elif n in ("v_mad_u64_u32", "v_mad_i64_i32"):
                lines += [f"{n} v[0:1], s4, v2, v3, v[4:5]", f"{n} v[2:3], null, s0, v1, 0",
                          f"{n} v[6:7], vcc_lo, v1, 0x12345678, s[10:11]", f"{n} v[0:1], s4, v2, v3, v[4:5] clamp",
                          f"{n} v[8:9], s5, -1, v2, 0"]
            elif n in ("v_add_co_u32", "v_sub_co_u32", "v_subrev_co_u32"):
                lines += [f"{n} v1, s4, v2, v3", f"{n} v1, vcc_lo, s2, v3", f"{n} v1, null, 64, v3",
                          f"{n} v1, s4, v2, 0x12345678", f"{n} v1, s4, v2, v3 clamp"]
            elif n in ("v_mul_lo_u32", "v_mul_hi_u32", "v_mul_hi_i32", "v_bcnt_u32_b32"):
                lines += [f"{n} v1, v2, v3", f"{n} v1, s2, v3", f"{n} v1, 0xaaaaaaab, v3", f"{n} v1, v2, 7",
                          f"{n} v1, s2, s3"]
            else:
                for a, b, c in [("v1", "v2", "v3"), ("s1", "v2", "v3"), ("v1", "s2", "s2"), ("0.5", "v2", "-1"),
                                ("v1", "0x12345678", "v3"), ("-v1", "|v2|", "-|v3|"), ("v1", "v2", "4.0")]:
                    lines.append(f"{n} v7, {a}, {b}, {c}")
                lines += [f"{n} v7, v1, v2, v3 clamp", f"{n} v7, v1, v2, v3 mul:4", f"{n} v7, -v1, v2, v3 clamp div:2"]
        elif fmt == "MIMG":
            for d, dmask in [("v4", "0x1"), ("v[4:5]", "0x3"), ("v[4:5]", "0x5"), ("v[4:6]", "0x7"), ("v[4:7]", "0xf"),
                             ("v4", "0x8"), ("v[0:2]", "0xe")]:
                lines.append(f"image_load {d}, v[8:9], s[12:19] dmask:{dmask} dim:SQ_RSRC_IMG_2D unorm")
            lines += ["image_load v[4:7], v[8:9], s[0:7] dmask:0xf dim:SQ_RSRC_IMG_2D",
                      "image_load v[4:7], v[8:9], s[24:31] dmask:0xf dim:SQ_RSRC_IMG_2D unorm glc",
                      "image_load v[4:7], v[8:9], s[24:31] dmask:0xf dim:SQ_RSRC_IMG_2D unorm slc dlc",
                      "image_load v[4:7], v[254:255], s[96:103] dmask:0xf dim:SQ_RSRC_IMG_2D unorm glc slc dlc"]
            # v0.15: sampling (descriptor and sampler anywhere for the decoder; buildRdnaProgram restricts them)
            for dmask, d in (("0x1", "v4"), ("0x5", "v[4:5]"), ("0xe", "v[4:6]"), ("0xf", "v[4:7]")):
                lines.append(f"image_sample {d}, v[8:9], s[8:15], s[12:15] dmask:{dmask} dim:SQ_RSRC_IMG_2D")
            lines += ["image_sample_lz v[0:3], v[2:3], s[0:7], s[4:7] dmask:0xf dim:SQ_RSRC_IMG_2D",
                      "image_sample_lz v[4:7], v[254:255], s[96:103], s[100:103] dmask:0xf dim:SQ_RSRC_IMG_2D glc slc dlc",
                      "image_sample_l v[0:3], v[2:4], s[16:23], s[20:23] dmask:0xf dim:SQ_RSRC_IMG_2D",
                      "image_sample_l v[10:11], v[5:7], s[24:31], s[4:7] dmask:0x9 dim:SQ_RSRC_IMG_2D glc",
                      "image_sample v[0:3], v[2:3], s[24:31], s[28:31] dmask:0xf dim:SQ_RSRC_IMG_2D dlc",
                      "image_sample_l v[0:3], [v4, v6, v8], s[8:15], s[12:15] dmask:0xf dim:SQ_RSRC_IMG_2D",  # NSA
                      "image_sample v[0:3], [v9, v4], s[16:23], s[20:23] dmask:0xf dim:SQ_RSRC_IMG_2D",
                      # v0.16: image_sample_b (bias, s, t)
                      "image_sample_b v[0:3], v[4:6], s[8:15], s[12:15] dmask:0xf dim:SQ_RSRC_IMG_2D",
                      "image_sample_b v[2:3], [v7, v1, v0], s[0:7], s[4:7] dmask:0x6 dim:SQ_RSRC_IMG_2D glc",
                      # v0.17: image_sample_d (ds/dx, dt/dx, ds/dy, dt/dy, s, t)
                      "image_sample_d v[0:3], v[4:9], s[8:15], s[12:15] dmask:0xf dim:SQ_RSRC_IMG_2D",
                      "image_sample_d v[10:12], [v4, v9, v2, v7, v1, v3], s[24:31], s[4:7] dmask:0xb dim:SQ_RSRC_IMG_2D dlc",
                      "image_sample_d v0, v[250:255], s[0:7], s[28:31] dmask:0x2 dim:SQ_RSRC_IMG_2D glc slc",
                      "image_load v[4:7], [v8, v2], s[12:19] dmask:0xf dim:SQ_RSRC_IMG_2D unorm",
                      "s_wqm_b32 exec_lo, exec_lo", "s_wqm_b32 s0, s1", "s_wqm_b32 s5, 0x12345678"]
        elif fmt == "SMEM":
            d = {1: "s1", 2: "s[2:3]", 4: "s[4:7]", 8: "s[8:15]", 16: "s[16:31]"}[
                {"s_buffer_load_dword": 1, "s_buffer_load_dwordx2": 2, "s_buffer_load_dwordx4": 4,
                 "s_buffer_load_dwordx8": 8, "s_buffer_load_dwordx16": 16}[n]]
            for rs in ["s[0:3]", "s[8:11]", "s[100:103]"]:
                for off in ["0x0", "0x4", "0xfffff", "s5", "s5 offset:0x20", "m0", "null"]:
                    lines.append(f"{n} {d}, {rs}, {off}")
            lines += [f"{n} {d}, s[4:7], 0x10 glc", f"{n} {d}, s[4:7], 0x10 dlc", f"{n} {d}, s[4:7], s9 glc dlc"]
        elif fmt == "MUBUF":
            if n in ("buffer_gl0_inv", "buffer_gl1_inv"):
                lines.append(n)
                continue
            k = 3 if "x3" in n else 4 if "x4" in n else 2 if "x2" in n else 1
            d = "v1" if k == 1 else f"v[1:{k}]"
            for addr in ["v0, s[0:3], 0 offen", "off, s[4:7], 0", "v7, s[8:11], s9 offen", "v255, s[96:99], m0 offen",
                         "off, s[0:3], -1", "v2, s[0:3], 64 offen", "off, s[12:15], 0x3f800000"]:
                lines.append(f"{n} {d}, {addr}")
            for flags in ["offset:4", "offset:4095", "glc", "slc", "dlc", "glc slc dlc", "offset:16 glc slc"]:
                lines.append(f"{n} {d}, v0, s[0:3], 0 offen {flags}")
        elif fmt == "DS":
            if n == "ds_swizzle_b32":
                for off in SWIZZLES:
                    lines.append(f"ds_swizzle_b32 v1, v2 offset:{off}")
                lines += ["ds_swizzle_b32 v1, v2", "ds_swizzle_b32 v255, v0 offset:swizzle(SWAP,1)"]
                continue
            ops = {"ds_write_b32": "v1, v2", "ds_write_b64": "v1, v[2:3]", "ds_write2_b32": "v1, v2, v3",
                   "ds_read_b32": "v1, v2", "ds_read_b64": "v[1:2], v2", "ds_read2_b32": "v[1:2], v3",
                   "ds_bpermute_b32": "v1, v2, v3"}.get(n, "v1, v2, v3" if "_rtn_" in n else "v1, v2")
            if "2_b32" in n:
                for o in ["", " offset0:1", " offset1:2", " offset0:1 offset1:2", " offset0:255 offset1:255"]:
                    lines.append(f"{n} {ops}{o}")
            else:
                for o in ["", " offset:4", " offset:65535", " offset:12"]:
                    lines.append(f"{n} {ops}{o}")
            lines.append(f"{n} {ops.replace('v1', 'v255', 1)}")
        elif fmt == "VINTRP":
            for k in range(24):
                d, v, attr, chan = 1 + (k * 37) % 255, (k * 11) % 256, (k * 5) % 33, "xyzw"[k % 4]
                src = ["p0", "p10", "p20"][k % 3] if n == "v_interp_mov_f32" else f"v{v}"
                lines.append(f"{n} v{d}, {src}, attr{attr}.{chan}")
        elif fmt == "EXP":
            for target in ["mrt0", "mrt1", "mrt4", "mrt7", "null", "pos0", "param0", "param7", "param31"]:
                for srcs in ["v0, v1, v2, v3", "v4, off, v6, off", "off, off, off, off", "v255, v254, v253, v252",
                             "off, v1, off, off"]:
                    for flags in ["", " done", " vm", " done vm"]:
                        lines.append(f"exp {target} {srcs}{flags}")
            for target in ["mrt2", "mrt3", "mrt5", "mrt6"]:
                lines.append(f"exp {target} v8, v9, v10, v11 vm")
            for src in ["v0", "v7", "v255"]:  # mrtz (v0.14): the depth alone, channel x
                for flags in ["", " done", " vm", " done vm"]:
                    lines.append(f"exp mrtz {src}, off, off, off{flags}")
    return lines


def dpp_controls(n):
    """DPP16 controls of RDNA 2, spread over the instructions (every value appears)."""
    ctrls = ["quad_perm:[0,1,2,3]", "quad_perm:[1,0,3,2]", "quad_perm:[3,3,3,3]", "quad_perm:[2,0,1,3]",
             "row_mirror", "row_half_mirror"]
    ctrls += [f"row_{k}:{i}" for k in ("shl", "shr", "ror", "share", "xmask") for i in range(1 if k in ("shl", "shr", "ror") else 0, 16)]
    h = sum(map(ord, n))
    picked = [ctrls[(h + 7 * i) % len(ctrls)] for i in range(6)]
    masks = ["row_mask:0xf bank_mask:0xf", "row_mask:0xa bank_mask:0x3", "row_mask:0x1 bank_mask:0xf bound_ctrl:1",
             "row_mask:0xf bank_mask:0x8 fi:1", "row_mask:0xf bank_mask:0xf bound_ctrl:1 fi:1", "row_mask:0x0 bank_mask:0x0"]
    return [f"{c} {m}" for c, m in zip(picked, masks)]


def swizzle_offsets():
    """ds_swizzle_b32 offsets: symbolic forms and a deterministic spread of the bit-mask and quad modes."""
    offs = ['swizzle(BITMASK_PERM,"ppppp")', "swizzle(SWAP,16)", "swizzle(SWAP,1)", "swizzle(REVERSE,8)",
            "swizzle(REVERSE,32)", "swizzle(BROADCAST,8,3)", "swizzle(BROADCAST,32,31)", "swizzle(BROADCAST,2,1)",
            "swizzle(QUAD_PERM,1,0,3,2)", "swizzle(QUAD_PERM,0,0,0,0)", 'swizzle(BITMASK_PERM,"01pip")',
            'swizzle(BITMASK_PERM,"iiiii")', 'swizzle(BITMASK_PERM,"10000")']
    x = 12345
    for _ in range(300):
        x = (x * 1103515245 + 12345) & 0x7FFFFFFF
        offs.append(str((x >> 8) & 0x7FFF))
    for q in range(0, 256, 7):
        offs.append(str(0x8000 | q))
    return offs


SWIZZLES = swizzle_offsets()


REFUSED = [  # outside the subset: decoded far enough to be named, then refused
    "v_mov_b32_dpp v1, v2 dpp8:[7,6,5,4,3,2,1,0]",  # DPP8
    "ds_permute_b32 v1, v2, v3",          # forward permutation
    "ds_swizzle_b32 v1, v2 offset:49443", # rotate mode (0xC000..)
    "buffer_load_dword v1, v0, s[0:3], 0 idxen",
    "buffer_load_format_x v1, v0, s[0:3], 0 offen",
    "buffer_load_ubyte v1, v0, s[0:3], 0 offen",
    "ds_write_b32 v1, v2 gds",
    "ds_read_u8 v1, v2",
    "tbuffer_load_format_x v1, v0, s[0:3], 0 format:[BUF_FMT_32_FLOAT] offen",
    "s_wqm_b64 s[0:1], s[2:3]",           # whole quad mode of wave64
    "v_div_scale_f32 v1, vcc_lo, v2, v2, v3",
    "v_fract_f32_e32 v1, v2",
    "s_and_b64 exec, exec, s[2:3]",       # wave64
    "global_load_dword v1, v[2:3], off",
    "s_load_dword s1, s[2:3], 0x0",
    "exp mrt0 v0, v0, v1, v1 compr",      # 16-bit packed export
    "exp pos1 v0, v1, v2, v3",
    "exp mrtz v0, v1, off, off",          # stencil and mask of mrtz (v0.14: the depth alone)
    "exp mrtz off, off, off, v3",
    "exp prim v0, off, off, off",         # primitive export (target 20)
    "v_interp_p1_f32_e64 v2, v0, attr1.x",
    "v_interp_p1ll_f16 v1, v0, attr0.x",
    "image_sample_c v[0:3], v[4:6], s[8:15], s[12:15] dmask:0xf dim:SQ_RSRC_IMG_2D",  # depth compare
    "image_sample_d_cl v[0:3], v[4:10], s[8:15], s[12:15] dmask:0xf dim:SQ_RSRC_IMG_2D",  # given derivatives, LOD clamp
    "image_sample_c_d v[0:3], v[4:10], s[8:15], s[12:15] dmask:0xf dim:SQ_RSRC_IMG_2D",  # depth compare, derivatives
    "image_sample_cd v[0:3], v[4:9], s[8:15], s[12:15] dmask:0xf dim:SQ_RSRC_IMG_2D",  # coarse derivatives
    "image_sample_b_cl v[0:3], v[4:7], s[8:15], s[12:15] dmask:0xf dim:SQ_RSRC_IMG_2D",  # LOD bias and clamp
    "image_gather4 v[0:3], v[4:5], s[8:15], s[12:15] dmask:0x1 dim:SQ_RSRC_IMG_2D",
    "image_sample v[0:3], v[4:5], s[8:15], s[12:15] dmask:0xf dim:SQ_RSRC_IMG_2D unorm",  # texel coordinates
    "image_sample v[0:3], v[4:6], s[8:15], s[12:15] dmask:0xf dim:SQ_RSRC_IMG_2D_ARRAY",
    "image_sample v[0:1], v[4:5], s[8:15], s[12:15] dmask:0xf dim:SQ_RSRC_IMG_2D d16",
    "image_load v[4:8], v[8:9], s[12:19] dmask:0xf dim:SQ_RSRC_IMG_2D unorm tfe",
    "image_load v[4:7], v[8:10], s[12:19] dmask:0xf dim:SQ_RSRC_IMG_2D_ARRAY unorm",
    "v_add_f16_e32 v1, v2, v3",
    "v_pk_add_f16 v1, v2, v3",
    "v_cndmask_b32_e64 v8, v1, v2, exec_lo",  # lane mask outside the SGPRs (LLVM itself flags it invalid)
    "v_add_f32_sdwa v1, v2, v3 dst_sel:DWORD dst_unused:UNUSED_PAD src0_sel:WORD_1 src1_sel:DWORD",
    "v_mad_u32_u16 v1, v2, v3, v4 op_sel:[1,0,0,0]",
]


def assemble_listing(name, lines):
    """Keeps the lines llvm-mc accepts, assembles them, returns the text and the listing."""
    with tempfile.TemporaryDirectory() as tmp:
        src = os.path.join(tmp, "a.s")
        kept = lines
        for _ in range(3):
            with open(src, "w") as f:
                f.write("\n".join(kept) + "\n")
            r = subprocess.run([MC] + MC_TARGET + ["-filetype=obj", src, "-o", os.path.join(tmp, "a.o")],
                               capture_output=True, text=True)
            bad = {int(m.group(1)) - 1 for m in re.finditer(r"a\.s:(\d+):\d+: error", r.stderr)}
            if not bad and r.returncode == 0:
                break
            kept = [l for i, l in enumerate(kept) if i not in bad]
        else:
            raise SystemExit(r.stderr)
        with open(os.path.join(RDNA, f"{name}.s"), "w") as f:
            f.write(f"// Generated by scripts/rdna-references.py ({len(kept)} lines accepted by llvm-mc).\n")
            f.write("\n".join(kept) + "\n")
        return extract(os.path.join(tmp, "a.o"), name, None)


def extract(obj, name, function):
    """Writes bin/<name>.bin (the .text bytes, or the function's) and expected/<name>.txt."""
    run([os.environ.get("OBJCOPY", "llvm-objcopy"), "-O", "binary", "--only-section=.text", obj, obj + ".bin"])
    data = open(obj + ".bin", "rb").read()
    if function:
        syms = run([READELF, "-s", obj])
        m = re.search(rf"\s([0-9a-f]+)\s+(\d+)\s+FUNC\s+\w+\s+\w+\s+\d+\s+{function}$", syms, re.M)
        start, size = int(m.group(1), 16), int(m.group(2))
        data = data[start:start + size]
    os.makedirs(os.path.join(RDNA, "bin"), exist_ok=True)
    os.makedirs(os.path.join(RDNA, "expected"), exist_ok=True)
    open(os.path.join(RDNA, "bin", f"{name}.bin"), "wb").write(data)
    listing = run([OBJDUMP, "-d", "--mcpu=gfx1030", "--no-leading-headers", obj])
    text = []
    for line in listing.splitlines():
        m = re.match(r"^\s*(.*?)\s*//\s*([0-9A-F]{12}):", line)
        if not m:
            continue
        ins, address = m.group(1), int(m.group(2), 16)
        if address >= len(data):
            continue  # s_code_end padding after the function
        text.append(f"{address:06x}  {ins}")
    open(os.path.join(RDNA, "expected", f"{name}.txt"), "w").write("\n".join(text) + "\n")
    return data, text


def config(obj):
    """Register / value pairs of .AMDGPU.config."""
    run([os.environ.get("OBJCOPY", "llvm-objcopy"), f"--dump-section=.AMDGPU.config={obj}.cfg", obj, obj + ".tmp"])
    raw = open(obj + ".cfg", "rb").read()
    return dict(struct.iter_unpack("<II", raw))


def main():
    data, text = assemble_listing("isa-subset", subset_lines())
    print(f"isa-subset : {len(text)} instructions, {len(data)} octets")
    data, text = assemble_listing("refused", REFUSED)
    print(f"refused : {len(text)} instructions")
    header = ["// Generated by scripts/rdna-references.py: the project's RDNA 2 (gfx1030) shaders (tests/rdna/*.ll),",
              "// compiled by the AMDGPU backend of LLVM. Machine code as 32-bit words; flags = output kind | float mode << 8.",
              "#pragma once", ""]
    cheader = ["// Generated by scripts/rdna-references.py: the project's RDNA 2 (gfx1030) compute shaders",
               "// (tests/rdna/cs_*.ll), compiled by the AMDGPU backend of LLVM. flags = float mode << 8 | LDS granules << 16.",
               "#pragma once", ""]
    gheader = ["// Generated by scripts/rdna-references.py: the project's RDNA 2 (gfx1030) graphics shaders (v0.12,",
               "// tests/rdna/gfx_*.ll), compiled by the AMDGPU backend of LLVM. flags = float mode << 8 | SPI_PS_INPUT_ADDR << 16.",
               "#pragma once", ""]
    with tempfile.TemporaryDirectory() as tmp:
        for ll in sorted(f for f in os.listdir(RDNA) if f.endswith(".ll")):
            name = ll[:-3]
            obj = os.path.join(tmp, name + ".o")
            src_text = open(os.path.join(RDNA, ll)).read()
            graphics = "define amdgpu_vs" in src_text or "define amdgpu_ps void" in src_text
            extra = COMPUTE if "define amdgpu_cs" in src_text or graphics else []
            run([LLC] + TARGET + extra + ["-O2", "-filetype=obj", os.path.join(RDNA, ll), "-o", obj])
            data, text = extract(obj, name, "main")
            cfg = config(obj)
            source = open(os.path.join(RDNA, ll)).read()
            ident = name.replace("-", "_")
            if graphics:  # graphics pipeline (v0.12): vertex shader, or pixel shader with interpolation and export
                vertex = "define amdgpu_vs" in source
                rsrc1 = cfg.get(0xB128 if vertex else 0xB028, 0)  # SPI_SHADER_PGM_RSRC1_VS / _PS
                float_mode = (rsrc1 >> 12) & 0xFF
                inputs = 0 if vertex else cfg.get(0x286D0, 0) & 0xFFFF  # SPI_PS_INPUT_ADDR: the VGPR layout
                if inputs & ~0x322:
                    raise SystemExit(f"{ll} : entrees 0x{inputs:X} hors de PERSP_CENTER, LINEAR_CENTER, POS_X/Y_FLOAT")
                open(os.path.join(RDNA, "bin", f"{name}.info"), "w").write(
                    f"kind {'vertex' if vertex else 'pixel-export'}\nfloat_mode 0x{float_mode:02X}\ninputs 0x{inputs:X}\n")
                words = struct.unpack(f"<{len(data) // 4}I", data)
                gheader.append(f"// {ll} : {len(text)} instructions, {len(data)} octets ({'sommets' if vertex else 'pixels'})")
                gheader.append(f"static const u32 rdna_{ident}_flags = 0x{float_mode:02X} << 8 | 0x{inputs:X}u << 16;")
                gheader.append(f"static const u32 rdna_{ident}[{len(words)}] = {{")
                for i in range(0, len(words), 6):
                    gheader.append("    " + ", ".join(f"0x{w:08X}" for w in words[i:i + 6]) + ",")
                gheader.append("};")
                print(f"{ll} : {len(text)} instructions, {'sommets' if vertex else 'pixels a export'}, mode flottant "
                      f"0x{float_mode:02X}, entrees 0x{inputs:X}")
                continue
            if "define amdgpu_cs" in source:  # compute shader (v0.11)
                rsrc1, rsrc2 = cfg.get(0xB848, 0), cfg.get(0xB84C, 0)  # COMPUTE_PGM_RSRC1 / RSRC2
                float_mode = (rsrc1 >> 12) & 0xFF
                lds = (rsrc2 >> 15) & 0x1FF                             # LDS_SIZE, 512-byte granules
                m = re.search(r'"amdgpu-flat-work-group-size"="(\d+),\d+"', source)
                g = re.search(r"; groupe : (\d+) x (\d+) x (\d+)", source)
                if not g:
                    raise SystemExit(f"{ll} : ligne '; groupe : X x Y x Z' manquante")
                group = [int(x) for x in g.groups()]
                if not m or int(m.group(1)) != group[0] * group[1] * group[2]:
                    raise SystemExit(f"{ll} : taille de groupe differente de amdgpu-flat-work-group-size")
                open(os.path.join(RDNA, "bin", f"{name}.info"), "w").write(
                    f"kind compute\nfloat_mode 0x{float_mode:02X}\nlds_bytes {lds * 512}\n"
                    f"group {group[0]} {group[1]} {group[2]}\n")
                words = struct.unpack(f"<{len(data) // 4}I", data)
                cheader.append(f"// {ll} : {len(text)} instructions, {len(data)} octets (calcul)")
                cheader.append(f"static const u32 rdna_{ident}_flags = 0x{float_mode:02X} << 8 | {lds} << 16;")
                cheader.append(f"static const u32 rdna_{ident}_group[3] = {{{group[0]}, {group[1]}, {group[2]}}};")
                cheader.append(f"static const u32 rdna_{ident}[{len(words)}] = {{")
                for i in range(0, len(words), 6):
                    cheader.append("    " + ", ".join(f"0x{w:08X}" for w in words[i:i + 6]) + ",")
                cheader.append("};")
                print(f"{ll} : {len(text)} instructions, calcul, mode flottant 0x{float_mode:02X}, LDS {lds * 512} "
                      f"octets, groupe {group}")
                continue
            rsrc1 = cfg.get(0xB028, 0)          # SPI_SHADER_PGM_RSRC1_PS
            float_mode = (rsrc1 >> 12) & 0xFF
            input_addr = cfg.get(0x286D0, 0)    # SPI_PS_INPUT_ADDR
            if input_addr & 0xFF != 0xFF:
                raise SystemExit(f"{ll} : entrees non allouees (SPI_PS_INPUT_ADDR = 0x{input_addr:X}) - "
                                 "attribut \"InitialPSInputAddr\"=\"65535\" manquant ?")
            packed = re.search(r"define amdgpu_ps float @main", source) is not None
            open(os.path.join(RDNA, "bin", f"{name}.info"), "w").write(
                f"float_mode 0x{float_mode:02X}\noutput {'packed' if packed else 'float4'}\n")
            words = struct.unpack(f"<{len(data) // 4}I", data)
            header.append(f"// {ll} : {len(text)} instructions, {len(data)} octets")
            header.append(f"static const u32 rdna_{ident}_flags = {1 if packed else 0} | 0x{float_mode:02X} << 8;")
            header.append(f"static const u32 rdna_{ident}[{len(words)}] = {{")
            for i in range(0, len(words), 6):
                header.append("    " + ", ".join(f"0x{w:08X}" for w in words[i:i + 6]) + ",")
            header.append("};")
            print(f"{ll} : {len(text)} instructions, mode flottant 0x{float_mode:02X}, sortie "
                  f"{'entiere' if packed else 'flottante'}")
    open(os.path.join(ROOT, "tests", "x86", "src", "rdna_shaders.h"), "w").write("\n".join(header) + "\n")
    open(os.path.join(ROOT, "tests", "x86", "src", "rdna_compute.h"), "w").write("\n".join(cheader) + "\n")
    open(os.path.join(ROOT, "tests", "x86", "src", "rdna_graphics.h"), "w").write("\n".join(gheader) + "\n")
    tool = run([LLC, "--version"]).splitlines()
    open(os.path.join(RDNA, "bin", "TOOLCHAIN.txt"), "w").write(
        "\n".join(l.strip() for l in tool if "version" in l.lower()) + "\n")


if __name__ == "__main__":
    main()
