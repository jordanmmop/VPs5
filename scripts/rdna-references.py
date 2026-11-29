#!/usr/bin/env python3
"""Builds the RDNA 2 (gfx1030) reference files of the project with the open-source
LLVM tools (llc, llvm-mc, llvm-objdump), so that building and testing PS5 Virtual
does not need them:

  tests/rdna/isa-subset.s          every instruction of the subset with varied operands
  tests/rdna/bin/<name>.bin        machine code (.text of the function / of the listing)
  tests/rdna/expected/<name>.txt   llvm-objdump listing (decoder reference)
  tests/rdna/bin/<name>.info       float mode and inputs read from .AMDGPU.config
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
            for k in ["0", "0x1234", "0x8000", "0xffff"]:
                lines.append(f"{n} s9, {k}")
        elif fmt == "SOPP":
            arg = {"s_nop": ["0", "7"], "s_endpgm": [""], "s_code_end": [""], "s_inst_prefetch": ["0x1", "0x2"],
                   "s_clause": ["0x1", "0x3f"],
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
            if n in ("v_mad_u64_u32", "v_mad_i64_i32"):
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
    return lines


REFUSED = [  # outside the subset: decoded far enough to be named, then refused
    "v_mbcnt_lo_u32_b32 v1, -1, 0",       # lane index: depends on the wave
    "s_wqm_b32 exec_lo, exec_lo",         # whole quad mode
    "v_div_scale_f32 v1, vcc_lo, v2, v2, v3",
    "v_fract_f32_e32 v1, v2",
    "s_and_b64 exec, exec, s[2:3]",       # wave64
    "global_load_dword v1, v[2:3], off",
    "ds_read_b32 v1, v2",
    "s_load_dword s1, s[2:3], 0x0",
    "exp mrt0 v0, v1, v2, v3 done vm",
    "image_sample v[0:3], v[4:5], s[8:15], s[16:19] dmask:0xf dim:SQ_RSRC_IMG_2D",
    "image_load v[4:7], v[8:9], s[12:19] dmask:0xf dim:SQ_RSRC_IMG_2D unorm tfe",
    "image_load v[4:7], v[8:9], s[12:19] dmask:0xf dim:SQ_RSRC_IMG_2D_ARRAY unorm",
    "v_add_f16_e32 v1, v2, v3",
    "v_pk_add_f16 v1, v2, v3",
    "v_cndmask_b32_e64 v8, v1, v2, exec_lo",  # lane mask outside the SGPRs (LLVM itself flags it invalid)
    "v_mov_b32_dpp v1, v2 quad_perm:[1,0,3,2] row_mask:0xf bank_mask:0xf",
    "v_add_f32_sdwa v1, v2, v3 dst_sel:DWORD dst_unused:UNUSED_PAD src0_sel:WORD_1 src1_sel:DWORD",
    "v_fma_f32 v1, v2, v3, v4 op_sel:[1,0,0,0]",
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
    with tempfile.TemporaryDirectory() as tmp:
        for ll in sorted(f for f in os.listdir(RDNA) if f.endswith(".ll")):
            name = ll[:-3]
            obj = os.path.join(tmp, name + ".o")
            run([LLC] + TARGET + ["-O2", "-filetype=obj", os.path.join(RDNA, ll), "-o", obj])
            data, text = extract(obj, name, "main")
            cfg = config(obj)
            rsrc1 = cfg.get(0xB028, 0)          # SPI_SHADER_PGM_RSRC1_PS
            float_mode = (rsrc1 >> 12) & 0xFF
            input_addr = cfg.get(0x286D0, 0)    # SPI_PS_INPUT_ADDR
            if input_addr & 0xFF != 0xFF:
                raise SystemExit(f"{ll} : entrees non allouees (SPI_PS_INPUT_ADDR = 0x{input_addr:X}) - "
                                 "attribut \"InitialPSInputAddr\"=\"65535\" manquant ?")
            source = open(os.path.join(RDNA, ll)).read()
            packed = re.search(r"define amdgpu_ps float @main", source) is not None
            open(os.path.join(RDNA, "bin", f"{name}.info"), "w").write(
                f"float_mode 0x{float_mode:02X}\noutput {'packed' if packed else 'float4'}\n")
            words = struct.unpack(f"<{len(data) // 4}I", data)
            ident = name.replace("-", "_")
            header.append(f"// {ll} : {len(text)} instructions, {len(data)} octets")
            header.append(f"static const u32 rdna_{ident}_flags = {1 if packed else 0} | 0x{float_mode:02X} << 8;")
            header.append(f"static const u32 rdna_{ident}[{len(words)}] = {{")
            for i in range(0, len(words), 6):
                header.append("    " + ", ".join(f"0x{w:08X}" for w in words[i:i + 6]) + ",")
            header.append("};")
            print(f"{ll} : {len(text)} instructions, mode flottant 0x{float_mode:02X}, sortie "
                  f"{'entiere' if packed else 'flottante'}")
    open(os.path.join(ROOT, "tests", "x86", "src", "rdna_shaders.h"), "w").write("\n".join(header) + "\n")
    tool = run([LLC, "--version"]).splitlines()
    open(os.path.join(RDNA, "bin", "TOOLCHAIN.txt"), "w").write(
        "\n".join(l.strip() for l in tool if "version" in l.lower()) + "\n")


if __name__ == "__main__":
    main()
