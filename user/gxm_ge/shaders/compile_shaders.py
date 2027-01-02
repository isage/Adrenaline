#!/usr/bin/env python3
# Copyright (C) 2026 shoui520
"""Compile the Cg shaders of the GE renderer into one C header.

Works with psp2cgc and with Vita3K-Shacc (https://github.com/shoui520/Vita3K-Shacc). Neither has
to know about #include or -D: every program goes through the C preprocessor of the SDK first.
"""

import argparse
import hashlib
import os
import queue
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))

SHADERS = [
    ("ge_v_through",    "ge_v_through.cg",    "sce_vp_psp2", "main"),
    ("ge_v_3d_unlit",   "ge_v_3d_unlit.cg",   "sce_vp_psp2", "main"),
    ("ge_v_3d_lit_dir", "ge_v_3d_lit_dir.cg", "sce_vp_psp2", "main"),
    ("ge_v_3d_lit",     "ge_v_3d_lit.cg",     "sce_vp_psp2", "main"),
    ("ge_v_point",      "ge_v_point.cg",      "sce_vp_psp2", "main"),
    ("ge_f_untex",    "ge_f_untex.cg",    "sce_fp_psp2", "main"),
    ("ge_f_tex_fast", "ge_f_tex_fast.cg", "sce_fp_psp2", "main"),
    ("ge_f_tex_gen",  "ge_f_tex_gen.cg",  "sce_fp_psp2", "main"),
    ("ge_f_blend_at",     "ge_f_blend_at.cg",     "sce_fp_psp2", "main"),
    ("ge_f_discard_fast", "ge_f_discard_fast.cg", "sce_fp_psp2", "main"),
    ("ge_f_discard",      "ge_f_discard_at.cg",   "sce_fp_psp2", "main"),
    ("ge_f_native",       "ge_f_native.cg",       "sce_fp_psp2", "main"),
    ("ge_clear_v",    "ge_util.cg",       "sce_vp_psp2", "clear_vs"),
    ("ge_clear_f",    "ge_util.cg",       "sce_fp_psp2", "clear_fs"),
    ("ge_blit_v",     "ge_util.cg",       "sce_vp_psp2", "blit_vs"),
    ("ge_blit_f",     "ge_util.cg",       "sce_fp_psp2", "blit_fs"),
    ("ge_lookup_f",   "ge_util.cg",       "sce_fp_psp2", "lookup_fs"),
]


# Texture coordinate sources of ge_v_3d_lit.cg; mirrors GE_VP_TG_SOURCES in ge_internal.h
TGSRC_COUNT = 6

# Light counts of ge_v_3d_lit.cg; mirrors GE_VP_LIT_CLASSES in ge_internal.h
LIT_COUNTS = [0, 1, 2, 4]

# (field, bit shift) layout of a fragment variant key; mirrors GE_FVAR_KEY() in ge_internal.h
FVAR_FIELDS = [("KIND", 0), ("TEX", 3), ("REPL", 4), ("TCC", 5), ("CD2", 6), ("LVL", 7), ("ASC", 9), ("ATE", 10)]


def frag_variants():
    """Every fragment variant reachable from select_frag_variant() in ge_parser.c."""
    out = []

    def add(kind, tex, repl, tcc, cd2, lvl, asc, ate):
        out.append(dict(KIND=kind, TEX=tex, REPL=repl, TCC=tcc, CD2=cd2, LVL=lvl, ASC=asc, ATE=ate))

    for lvl in range(3):
        for asc in range(2):
            add(0, 0, 0, 0, 0, lvl, asc, 0)
    for repl in range(2):
        for tcc in range(2):
            for cd2 in range(2):
                for lvl in range(3):
                    add(0, 1, repl, tcc, cd2, lvl, 0, 0)
                    add(0, 1, repl, tcc, cd2, lvl, 1, 0)
                    add(1, 1, repl, tcc, cd2, lvl, 0, 0)
                    add(2, 1, repl, tcc, cd2, lvl, 0, 0)
                add(3, 1, repl, tcc, cd2, 0, 0, 1)
            add(4, 1, repl, tcc, 0, 0, 0, 1)
    for repl in range(2):
        for tcc in range(2):
            for lvl in range(2):
                for asc in range(2):
                    add(5, 1, repl, tcc, 0, lvl, asc, 0)
            add(6, 1, repl, tcc, 0, 0, 0, 0)
            add(7, 1, repl, tcc, 0, 0, 0, 0)
    for repl in range(2):
        for cd2 in range(2):
            add(3, 1, repl, 0, cd2, 0, 0, 0)
    add(4, 0, 0, 0, 0, 0, 0, 0)
    for repl in range(2):
        add(8, 1, repl, 0, 0, 0, 0, 0)
        for tcc in range(2):
            for asc in range(2):
                add(9, 1, repl, tcc, 0, 0, asc, 0)
    for tcc in range(2):
        add(10, 1, 0, tcc, 0, 0, 0, 0)
    for repl in range(2):
        for tcc in range(2):
            add(11, 1, repl, tcc, 0, 0, 0, 0)
        add(12, 1, repl, 0, 0, 0, 0, 0)
    return out


def variant_key(defs) -> int:
    # The fourth bit of KIND found no room next to the others
    key = sum(defs[name] << shift for name, shift in FVAR_FIELDS if name != "KIND")
    return key | (defs["KIND"] & 7) | ((defs["KIND"] >> 3) << 11)


class Compiler:
    """psp2cgc or vita3k-shacc, whichever the path names."""

    def __init__(self, path, shacc_configs):
        self.path = path
        self.is_shacc = "shacc" in os.path.basename(path).lower()
        self.is_exe = path.lower().endswith(".exe") and os.name != "nt"
        if self.is_shacc and not shacc_configs:
            raise SystemExit("vita3k-shacc needs --shacc-config, see its README")

        # One vita3k-shacc runs per config, because each one locks its Vita filesystem
        self.slots = queue.Queue()
        for slot in shacc_configs if self.is_shacc else range(4):
            self.slots.put(slot)
        self.jobs = self.slots.qsize()

    def flags(self, profile):
        if self.is_shacc:
            return ["-O3", "-fastmath"] if profile == "sce_fp_psp2" else ["-O3"]
        # The same vertex must get the same depth from every program
        return ["-fastmath", "-invpos"] if profile == "sce_vp_psp2" else ["-fastmath"]

    def native(self, path):
        if not self.is_exe:
            return path
        return subprocess.check_output(["wslpath", "-w", path], text=True).strip()

    def compile(self, src, profile, entry, out):
        slot = self.slots.get()
        try:
            open(out, "wb").close()
            cmd = [self.path, "-profile", profile, "-entry", entry, *self.flags(profile)]
            if self.is_shacc:
                cmd[1:1] = ["--config", slot, "--timeout", "60"]
            cmd += ["-o", self.native(out), self.native(src)]
            res = subprocess.run(cmd, stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=90)
        finally:
            self.slots.put(slot)
        if res.returncode != 0 or os.path.getsize(out) == 0:
            raise RuntimeError(f"{src}: {res.stdout}\n{res.stderr}")


def preprocess(cpp, src, defs):
    cmd = [cpp, "-E", "-P", "-undef", "-x", "c", f"-I{HERE}"]
    cmd += [f"-D{name}={val}" for name, val in defs.items()] + [os.path.join(HERE, src)]
    return subprocess.run(cmd, check=True, capture_output=True, text=True).stdout


def emit_array(lines, name: str, data: bytes) -> None:
    lines.append(f"static const uint8_t __attribute__((aligned(16))) {name}[{len(data)}] = {{")
    for i in range(0, len(data), 16):
        chunk = ", ".join(f"0x{b:02X}" for b in data[i : i + 16])
        lines.append(f"\t{chunk},")
    lines.append("};")
    lines.append("")


def sources_hash() -> str:
    """Fingerprint of everything the header is generated from. Line endings do not matter."""
    names = sorted(n for n in os.listdir(HERE) if n.endswith((".cg", ".cgh")) or n == "compile_shaders.py")
    total = hashlib.sha256()
    for name in names:
        with open(os.path.join(HERE, name), "rb") as f:
            digest = hashlib.sha256(f.read().replace(b"\r", b"")).hexdigest()
        total.update(f"{name} {digest}\n".encode())
    return total.hexdigest()


HASH_LINE = "/* Sources SHA256: {} */"


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--check", metavar="HEADER", help="only test that HEADER matches the shader sources")
    ap.add_argument("--only", metavar="SOURCE", help="only compile the programs of SOURCE into the cache")
    ap.add_argument("--compiler", help="path of psp2cgc or vita3k-shacc")
    ap.add_argument("--shacc-config", action="append", default=[], help="config of vita3k-shacc, one per parallel job")
    ap.add_argument("--cpp", default="arm-vita-eabi-gcc", help="C compiler, used as preprocessor")
    ap.add_argument("--cache", help="directory for compiled programs, kept between builds")
    ap.add_argument("-o", dest="out", help="header to write")
    args = ap.parse_args()

    if args.check:
        with open(args.check, encoding="utf-8") as f:
            return 0 if HASH_LINE.format(sources_hash()) in f.read().splitlines() else 2
    if not (args.compiler and args.cache and (args.out or args.only)):
        ap.error("--compiler, --cache and -o or --only are required to compile")

    compiler = Compiler(args.compiler, args.shacc_config)
    cache = os.path.abspath(args.cache)
    os.makedirs(cache, exist_ok=True)

    lines = [
        "/* Auto-generated by compile_shaders.py — do not edit. */",
        "/* Copyright (C) 2026 shoui520 */",
        HASH_LINE.format(sources_hash()),
        "#ifndef GE_SHADERS_GXP_H",
        "#define GE_SHADERS_GXP_H",
        "",
        "#include <stdint.h>",
        "",
    ]

    jobs = []  # (array symbol, source, profile, entry, defines)
    for sym, src, profile, entry in SHADERS:
        jobs.append((f"g_{sym}_gxp", src, profile, entry, {}))

    lit_vars = [(nl, spec) for nl in range(5) for spec in range(2)]
    for nl, spec in lit_vars:
        jobs.append((f"g_ge_v_lit_dir_l{nl}s{spec}_gxp", "ge_v_3d_lit_dir.cg", "sce_vp_psp2", "main",
                     dict(NL=nl, SPEC=spec)))

    tg_vars = [(src, nl) for src in range(TGSRC_COUNT) for nl in LIT_COUNTS]
    for src, nl in tg_vars:
        jobs.append((f"g_ge_v_lit_tg{src}l{nl}_gxp", "ge_v_3d_lit.cg", "sce_vp_psp2", "main",
                     dict(TGSRC=src, NL=nl)))

    # Twins with exact scissor planes; the 2D program comes last (see GE_VP_CLIP_THROUGH)
    clip_vars = [("ge_v_3d_lit.cg", dict(TGSRC=src, NL=nl, CLIP=1)) for src, nl in tg_vars]
    clip_vars.append(("ge_v_through.cg", dict(CLIP=1)))
    for i, (src, defs) in enumerate(clip_vars):
        jobs.append((f"g_ge_v_clip_{i}_gxp", src, "sce_vp_psp2", "main", defs))

    fvars = sorted(frag_variants(), key=variant_key)
    for defs in fvars:
        jobs.append((f"g_ge_f_var_{variant_key(defs):03x}_gxp", "ge_f_var.cg", "sce_fp_psp2", "main", defs))

    if args.only:
        jobs = [job for job in jobs if job[1] == os.path.basename(args.only)]

    def build(job):
        """Path of the compiled program. Only programs that changed are compiled again."""
        _, src, profile, entry, defs = job
        text = preprocess(args.cpp, src, defs)
        ident = "\0".join([os.path.basename(args.compiler), profile, entry, *compiler.flags(profile), text])
        path = os.path.join(cache, hashlib.sha256(ident.encode()).hexdigest()[:32])
        if not os.path.exists(path + ".gxp"):
            with open(path + ".cg", "w", encoding="utf-8") as f:
                f.write(text)
            compiler.compile(path + ".cg", profile, entry, path + ".tmp")
            os.replace(path + ".tmp", path + ".gxp")
        return path + ".gxp"

    try:
        with ThreadPoolExecutor(max_workers=compiler.jobs) as pool:
            paths = list(pool.map(build, jobs))
    except RuntimeError as err:
        print(f"FAILED {err}", file=sys.stderr)
        return 1

    if args.only:
        return 0

    total = 0
    for (name, *_), path in zip(jobs, paths):
        with open(path, "rb") as f:
            data = f.read()
        total += len(data)
        emit_array(lines, name, data)

    lines.append("/* Directional-lit vertex programs indexed by (active lights * 2 + specular) */")
    lines.append(f"static const uint8_t * const g_ge_v_lit_dir_vars[{len(lit_vars)}] = {{")
    lines += [f"\tg_ge_v_lit_dir_l{nl}s{spec}_gxp," for nl, spec in lit_vars]
    lines += ["};", ""]

    lines.append("/* Lit programs indexed by (texture coordinate source * 4 + light count class) */")
    lines.append(f"static const uint8_t * const g_ge_v_lit_tg_vars[{len(tg_vars)}] = {{")
    lines += [f"\tg_ge_v_lit_tg{src}l{nl}_gxp," for src, nl in tg_vars]
    lines += ["};", ""]

    lines.append("/* Exact-scissor twins of the lit programs above, then of the 2D program */")
    lines.append(f"static const uint8_t * const g_ge_v_clip_vars[{len(clip_vars)}] = {{")
    lines += [f"\tg_ge_v_clip_{i}_gxp," for i in range(len(clip_vars))]
    lines += ["};", ""]

    lines.append("/* Specialized fragment programs (key layout: GE_FVAR_KEY in ge_internal.h) */")
    lines.append(f"static const struct {{ uint32_t key; const uint8_t *gxp; }} g_ge_f_vars[{len(fvars)}] = {{")
    lines += [f"\t{{ 0x{variant_key(d):03X}U, g_ge_f_var_{variant_key(d):03x}_gxp }}," for d in fvars]
    lines += ["};", "", "#endif /* GE_SHADERS_GXP_H */"]

    with open(args.out, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines) + "\n")

    print(f"Wrote {args.out}: {len(jobs)} programs ({len(fvars)} fragment variants), {total} bytes")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
