#!/usr/bin/env python3
"""cpu-check.py - what runs on a CI runner of any architecture (arm64 NEON, x64 RTCD), with a synthetic
speech-like signal (no corpus is needed or shipped): old and new libopus built by build-variant.py,
  - encode with both, scan the packets (60 ms, CBR length, LBRR, bandwidth ceiling),
  - decode every stream with both at complexity 4 (normative decoder: must be bit-identical old vs new),
    and at complexity 7 (OSCE NoLACE + deep PLC, with loss and FEC: must run clean),
  - CPU time per 60 ms frame (encoder, decoder, concealment, FEC decode), old and new interleaved.
usage: cpu-check.py <old_bin> <new_bin> <workdir> <out.json>
"""
import json, os, subprocess, sys
import numpy as np

FS, FRAME = 48000, 2880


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
        # two-pole resonator, block-free (scipy-less) via lfilter-like loop is slow: use FFT filtering
        freqs = np.fft.rfftfreq(n, 1 / FS)
        H = 1.0 / (1 + 1j * (freqs - fc) / bw) + 1.0 / (1 + 1j * (freqs + fc) / bw)
        form += g * np.fft.irfft(np.fft.rfft(src) * np.abs(H), n)
    fric = rng.randn(n) * 0.15 * np.clip(np.sin(2 * np.pi * 1.1 * t + 1.0), 0, None)
    x = form * env + fric
    x = x / np.abs(x).max() * 9000
    return x.astype("<i2")


def main():
    old, new, wd, out = sys.argv[1:5]
    os.makedirs(wd, exist_ok=True)
    bins = {"old": old, "new": new}
    res = {"versions": {k: json.loads(run([b, "info"]))["version"] for k, b in bins.items()}, "machine": os.uname().machine}
    pcm = os.path.join(wd, "speech.s16")
    x = synth(20, 1)
    x[: (len(x) // FRAME) * FRAME].tofile(pcm)
    res["interop"] = {}
    for c in ("fb", "wb", "nb"):
        row = {}
        pk = {}
        for v, b in bins.items():
            p = os.path.join(wd, "%s.%s.pkt" % (v, c))
            run([b, "enc", pcm, p, c])
            sc = [json.loads(l) for l in run([b, "scan", p]).splitlines()]
            pk[v] = p
            row[v + "_encoder"] = {"packets": len(sc), "lengths": sorted(set(q["len"] for q in sc)), "all_60ms": all(q["samples"] == FRAME for q in sc),
                                   "max_bw": max(q["bw"] for q in sc), "lbrr_fraction": round(sum(1 for q in sc if q["lbrr"] == 1) / len(sc), 3)}
        same = 0
        for e in ("old", "new"):
            o = {}
            for d, b in bins.items():
                f = os.path.join(wd, "d4.%s.s16" % d)
                run([b, "dec", pk[e], "-", f, "4"])
                o[d] = np.fromfile(f, dtype="<i2").astype(np.int32)
            row["cplx4_%s_stream_max_diff_old_vs_new_decoder" % e] = int(np.abs(o["old"] - o["new"]).max())
        npk = len(open(pk["old"], "rb").read()) and len([1 for _ in run([bins["old"], "scan", pk["old"]]).splitlines()])
        mask = os.path.join(wd, "mask.txt")
        rs = np.random.RandomState(7)
        open(mask, "w").write("".join("1" if rs.rand() < 0.1 else "0" for _ in range(npk)))
        for e in ("old", "new"):
            for d, b in bins.items():
                run([b, "dec", pk[e], mask, os.path.join(wd, "d7.s16"), "7"])
        row["cplx7_loss10_all_four_pairs_decoded_clean"] = True
        res["interop"][c] = row
    cpu = {"old": [], "new": []}
    for rep in range(5):
        for v, b in bins.items():
            cpu[v].append(json.loads(run([b, "cpu", pcm, "2"])))
    summ = {}
    for v in cpu:
        summ[v] = {k: round(float(np.median([r[k] for r in cpu[v]])), 1) for k in ("enc_us_median", "enc_us_p90", "dec_us_median", "dec_us_p90", "plc_us_median", "fec_us_median")}
        summ[v]["version"] = cpu[v][0]["version"]
        summ[v]["runs"] = cpu[v]
    res["cpu_us_per_60ms_frame"] = summ
    json.dump(res, open(out, "w"), indent=1)
    print(json.dumps({k: v for k, v in res.items() if k != "cpu_us_per_60ms_frame"}, indent=1))
    print(json.dumps({v: {k: x for k, x in s.items() if k != "runs"} for v, s in summ.items()}, indent=1))


main()
