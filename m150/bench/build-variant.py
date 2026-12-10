#!/usr/bin/env python3
"""build-variant.py - compile the libopus that third_party/opus/BUILD.gn describes (after
the series patches that touch it) with gcc/clang, link it with opusbench.c, for one
architecture. The source list is read from the BUILD.gn itself, so what is measured is the
file set and the defines the shipped build uses (arm64: NEON intrinsics presumed, no dotprod,
no RTCD; x64: RTCD with SSE2/SSE4.1/AVX2), not a build of upstream with its own configure.

usage: build-variant.py <tree> <arch x64|arm64> <outdir> [--cc gcc] [--bench opusbench.c] [--no-dotprod]
  --no-dotprod  arm64 only: leave out the run-time dot-product kernels the BUILD.gn describes (OPUS_HAVE_RTCD,
                OPUS_ARM_MAY_HAVE_DOTPROD, dnn/arm/nnet_dotprod.c, arm_dnn_map.c, celt/arm/armcpu.c): the NEON-only
                build the pipeline shipped before P4a's dotprod revision. Without the flag the BUILD.gn decides.
  <tree>   directory that contains opus/BUILD.gn and opus/src (a patched third_party)
Writes <outdir>/opusbench and <outdir>/opusbench.json (file count, defines, compiler).
"""
import json, os, re, subprocess, sys, concurrent.futures as cf

def main():
    a = sys.argv[1:]
    tree, arch, out = a[0], a[1], a[2]
    cc = "gcc"; bench = os.path.join(os.path.dirname(os.path.abspath(__file__)), "opusbench.c")
    i = 3
    no_dot = False
    while i < len(a):
        if a[i] == "--no-dotprod": no_dot = True; i += 1
        elif a[i] == "--cc": cc = a[i + 1]; i += 2
        elif a[i] == "--bench": bench = a[i + 1]; i += 2
        else: raise SystemExit("bad arg " + a[i])
    gn = open(os.path.join(tree, "opus", "BUILD.gn")).read()
    srcs = set(re.findall(r'"(src/[A-Za-z0-9_/\.\-]+\.c)"', gn))
    bad = ["tests/", "opus_demo", "opus_compare", "dump_modes", "/xtensa/", "mips", "/fixed/"]
    if arch == "x64":
        bad += ["/arm/"]
    elif arch == "arm64":
        bad += ["/x86/"]
    else:
        raise SystemExit("arch must be x64 or arm64")
    gn_dot = '"OPUS_ARM_MAY_HAVE_DOTPROD",' in gn
    dot = arch == "arm64" and gn_dot and not no_dot
    if arch == "arm64" and not dot:
        bad += ["nnet_dotprod.c", "arm_dnn_map.c", "celt/arm/armcpu.c"]
    srcs = sorted(s for s in srcs if not any(b in s for b in bad))
    ver = re.search(r'PACKAGE_VERSION=\\"([0-9.]+)\\"', gn)
    defs = ["OPUS_BUILD", "OPUS_EXPORT=", "ENABLE_HARDENING", "USE_ALLOCA", "HAVE_ALLOCA_H", "HAVE_LRINT", "HAVE_LRINTF",
            "ENABLE_DEEP_PLC", "ENABLE_OSCE", "DISABLE_DEBUG_FLOAT", "CHROMIUM_NO_LOGGING"]
    if ver: defs.append('PACKAGE_VERSION="%s"' % ver.group(1))
    if "\"DISABLE_BBWENET\"," in gn: defs.append("DISABLE_BBWENET")
    if arch == "x64":
        defs += ["OPUS_HAVE_RTCD", "CPU_INFO_BY_C", "OPUS_X86_MAY_HAVE_SSE", "OPUS_X86_MAY_HAVE_SSE2", "OPUS_X86_PRESUME_SSE",
                 "OPUS_X86_PRESUME_SSE2", "OPUS_X86_MAY_HAVE_SSE4_1"]
        if "\"OPUS_X86_MAY_HAVE_AVX2\"," in gn: defs.append("OPUS_X86_MAY_HAVE_AVX2")
    else:
        defs += ["OPUS_ARM_MAY_HAVE_NEON", "OPUS_ARM_MAY_HAVE_NEON_INTR", "OPUS_ARM_PRESUME_NEON", "OPUS_ARM_PRESUME_NEON_INTR",
                 "OPUS_ARM_PRESUME_AARCH64_NEON_INTR"]
        if dot: defs += ["OPUS_HAVE_RTCD", "OPUS_ARM_MAY_HAVE_DOTPROD"]
    inc = ["src/include", "src", "src/celt", "src/silk", "src/silk/fixed", "src/silk/float", "src/dnn"]
    os.makedirs(out, exist_ok=True)
    objdir = os.path.join(out, "obj"); os.makedirs(objdir, exist_ok=True)
    base = [cc, "-c", "-O2", "-w"] + ["-D" + d for d in defs] + ["-I" + os.path.join(tree, "opus", i) for i in inc]
    def comp(s):
        o = os.path.join(objdir, s.replace("/", "_") + ".o")
        fl = []
        if "sse4_1" in s: fl = ["-msse4.1"]
        elif "sse2" in s: fl = ["-msse2"]
        elif "avx" in s: fl = ["-mavx", "-mfma", "-mavx2"]
        elif s.endswith("nnet_dotprod.c"): fl = ["-march=armv8.2-a+dotprod"]
        r = subprocess.run(base + fl + [os.path.join(tree, "opus", s), "-o", o], capture_output=True, text=True)
        if r.returncode: raise SystemExit("compile failed: %s\n%s" % (s, r.stderr[:2000]))
        return o
    with cf.ThreadPoolExecutor(max_workers=int(os.environ.get("JOBS", "2"))) as ex:
        objs = list(ex.map(comp, srcs))
    exe = os.path.join(out, "opusbench")
    bdefs = ["-DBENCH_ARM_RTCD=1"] if dot else []
    r = subprocess.run([cc, "-O2", "-w", "-I" + os.path.join(tree, "opus", "src", "include")] + bdefs + [bench] + objs + ["-lm", "-o", exe], capture_output=True, text=True)
    if r.returncode: raise SystemExit("link failed:\n" + r.stderr[:3000])
    json.dump({"arch": arch, "files": len(srcs), "defines": defs, "dotprod_build": dot, "cc": subprocess.run([cc, "--version"], capture_output=True, text=True).stdout.split("\n")[0]},
              open(os.path.join(out, "opusbench.json"), "w"), indent=1)
    print("built", exe, len(srcs), "files")

main()
