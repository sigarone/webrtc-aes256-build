#!/usr/bin/env python3
"""dotprod-check.py - the NEON-only build against the build with the run-time dot-product kernels (P4a), same source
tree, same compiler, on an arm64 runner that has FEAT_DotProd:
  - the dotprod build must really have picked the dotprod kernels (info: arm_arch == 4), the NEON-only one must not;
  - decode every stream (encoded with the NEON build, so both decoders get the same bytes) at decoder complexity 7
    (OSCE NoLACE + deep PLC) clean and with 10 % packet loss, and compare the PCM: max absolute difference and the
    SNR of the difference against the signal; PESQ-WB and STOI of one against the other when pesq/pystoi import;
  - CPU time per 60 ms frame of the decoder (clean, concealment, FEC decode), interleaved, medians of 7 runs, and the
    delta in percent.
usage: dotprod-check.py <neon_bin> <dotprod_bin> <workdir> <out.json>
"""
import json, os, subprocess, sys
import numpy as np

FS, FRAME = 48000, 2880
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))


def run(cmd):
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        raise SystemExit("failed: %s\n%s" % (" ".join(cmd), r.stderr[:2000]))
    return r.stdout


def synth(seconds, seed):
    rng = np.random.RandomState(seed)
    n = FS * seconds
    t = np.arange(n) / FS
    f0 = 110 + 40 * np.sin(2 * np.pi * 0.35 * t) + 15 * np.sin(2 * np.pi * 1.7 * t)
    ph = 2 * np.pi * np.cumsum(f0) / FS
    src = sum(np.sin(k * ph) / k for k in range(1, 40))
    env = np.clip(np.sin(2 * np.pi * 3.2 * t), 0, None) ** 0.7
    form = np.zeros(n)
    for fc, bw, g in ((700, 90, 1.0), (1220, 110, 0.7), (2600, 160, 0.4), (3300, 200, 0.2)):
        freqs = np.fft.rfftfreq(n, 1 / FS)
        H = 1.0 / (1 + 1j * (freqs - fc) / bw) + 1.0 / (1 + 1j * (freqs + fc) / bw)
        form += g * np.fft.irfft(np.fft.rfft(src) * np.abs(H), n)
    fric = rng.randn(n) * 0.15 * np.clip(np.sin(2 * np.pi * 1.1 * t + 1.0), 0, None)
    x = form * env + fric
    return (x / np.abs(x).max() * 9000).astype("<i2")


def quality(a, b):
    """PESQ-WB and STOI of b (dotprod decode) against a (NEON decode), 16 kHz; None when the modules are missing."""
    try:
        from scipy.signal import resample_poly
        from pesq import pesq
        from pystoi import stoi
    except Exception:
        return None
    x = resample_poly(a.astype(float), 1, 3) / 32768
    y = resample_poly(b.astype(float), 1, 3) / 32768
    try:
        return {"pesq_wb": round(float(pesq(16000, x.astype(np.float32), y.astype(np.float32), "wb")), 3),
                "stoi": round(float(stoi(x, y, 16000)), 4)}
    except Exception as e:
        return {"error": str(e)[:120]}


def main():
    neon, dot, wd, out = sys.argv[1:5]
    os.makedirs(wd, exist_ok=True)
    info = {"neon": json.loads(run([neon, "info"])), "dotprod": json.loads(run([dot, "info"]))}
    res = {"machine": os.uname().machine, "info": info}
    res["dotprod_kernels_selected"] = info["dotprod"].get("arm_arch") == 4
    res["neon_build_has_no_rtcd"] = "arm_arch" not in info["neon"]
    pcm = os.path.join(wd, "speech.s16")
    x = synth(20, 1)
    x[: (len(x) // FRAME) * FRAME].tofile(pcm)
    res["decode"] = {}
    ok = True
    for c in ("fb", "wb", "nb"):
        pk = os.path.join(wd, "%s.pkt" % c)
        run([neon, "enc", pcm, pk, c])
        npk = len(run([neon, "scan", pk]).splitlines())
        rs = np.random.RandomState(7)
        mask = os.path.join(wd, "mask.txt")
        open(mask, "w").write("".join("1" if rs.rand() < 0.1 else "0" for _ in range(npk)))
        for name, m in (("clean", "-"), ("loss10", mask)):
            o = {}
            for v, b in (("neon", neon), ("dotprod", dot)):
                f = os.path.join(wd, "d.%s.s16" % v)
                run([b, "dec", pk, m, f, "7"])
                o[v] = np.fromfile(f, dtype="<i2")
            n = min(len(o["neon"]), len(o["dotprod"]))
            a, b2 = o["neon"][:n].astype(np.int32), o["dotprod"][:n].astype(np.int32)
            d = np.abs(a - b2)
            sig = float(np.mean(a.astype(float) ** 2)) + 1e-9
            err = float(np.mean((a - b2).astype(float) ** 2)) + 1e-12
            row = {"samples": n, "same_length": len(o["neon"]) == len(o["dotprod"]), "max_abs_diff": int(d.max()), "identical_samples_pct": round(100.0 * float(np.mean(d == 0)), 2),
                   "snr_of_difference_db": round(10 * np.log10(sig / err), 1)}
            q = quality(a, b2)
            if q is not None:
                row["neon_vs_dotprod"] = q
            res["decode"]["%s_%s" % (c, name)] = row
            if row["snr_of_difference_db"] < 60 or not row["same_length"]:
                ok = False
    res["decode_within_tolerance"] = ok
    cpu = {"neon": [], "dotprod": []}
    for rep in range(7):
        for v, b in (("neon", neon), ("dotprod", dot)):
            cpu[v].append(json.loads(run([b, "cpu", pcm, "2"])))
    keys = ("dec_us_median", "dec_us_p90", "plc_us_median", "fec_us_median", "enc_us_median")
    summ = {v: {k: round(float(np.median([r[k] for r in cpu[v]])), 1) for k in keys} for v in cpu}
    summ["delta_pct"] = {k: round(100.0 * (summ["dotprod"][k] - summ["neon"][k]) / summ["neon"][k], 1) if summ["neon"][k] > 0 else None for k in keys}
    res["cpu_us_per_60ms_frame"] = summ
    json.dump(res, open(out, "w"), indent=1)
    print(json.dumps(res, indent=1))
    if not res["dotprod_kernels_selected"] or not ok:
        sys.exit("dotprod build did not select the dotprod kernels, or the decode left the tolerance (see above)")


main()
