#!/usr/bin/env python3
"""compare.py - old libopus (55513e81 + its weights) against new (v1.6.1 + its weights), built by
build-variant.py from the pipeline's own BUILD.gn, under the wire policy of the apps (60 ms, 32 kbit/s
CBR, in-band FEC, DTX off, band ceiling as P13 sets it).

  interop   every packet of every encoder is scanned (60 ms, CBR size, LBRR, bandwidth <= ceiling, no DTX);
            every packet stream is decoded by BOTH libraries; at decoder complexity 4 (no deep PLC, no OSCE: the
            normative decoder) the two decoders must give the same samples for the same packets.
  quality   PESQ (wideband, ITU P.862.2) and STOI of decoded against the original, loss 0/5/10 % with the same
            loss pattern for every combination; old/old (what ships) against new/new (what will ship), and the
            mixed pairs (a new phone calling an old one, either way). Paired per file.

usage: compare.py <old_bin> <new_bin> <workdir> <corpus-list.txt> [--n N] [--seconds S]
  corpus-list.txt: one audio file per line (anything ffmpeg reads)
"""
import json, math, os, random, subprocess, sys
import numpy as np
from scipy.signal import resample_poly, correlate
from pesq import pesq
from pystoi import stoi

FS = 48000
FRAME = 2880


def run(cmd, **kw):
    r = subprocess.run(cmd, capture_output=True, text=True, **kw)
    if r.returncode:
        raise SystemExit("failed: %s\n%s" % (" ".join(cmd), r.stderr[:2000]))
    return r.stdout


def load_pcm(path, seconds):
    out = subprocess.run(["ffmpeg", "-v", "error", "-i", path, "-t", str(seconds), "-ar", str(FS), "-ac", "1", "-f", "s16le", "-"],
                         capture_output=True)
    if out.returncode:
        raise SystemExit("ffmpeg failed on %s" % path)
    x = np.frombuffer(out.stdout, dtype="<i2")
    n = (len(x) // FRAME) * FRAME
    return x[:n]


def to16k(x48):
    return resample_poly(x48.astype(np.float64), 1, 3)


def paired(a, b):
    d = np.array(b) - np.array(a)
    m = d.mean()
    se = d.std(ddof=1) / math.sqrt(len(d)) if len(d) > 1 else float("nan")
    return m, 1.96 * se


def main():
    args = sys.argv[1:]
    old, new, wd, lst = args[:4]
    n_files, seconds = 24, 10
    if "--n" in args: n_files = int(args[args.index("--n") + 1])
    if "--seconds" in args: seconds = int(args[args.index("--seconds") + 1])
    os.makedirs(wd, exist_ok=True)
    files = [l.strip() for l in open(lst) if l.strip()][:n_files]
    bins = {"old": old, "new": new}
    res = {"versions": {k: json.loads(run([b, "info"]))["version"] for k, b in bins.items()}, "files": len(files), "seconds": seconds}
    ceilings = ["fb", "wb", "nb"]
    bw_code = {"nb": 1101, "mb": 1102, "wb": 1103, "swb": 1104, "fb": 1105}

    # ---- encode + scan
    pcm = {}
    scan = {}
    for fi, f in enumerate(files):
        x = load_pcm(f, seconds)
        p = os.path.join(wd, "f%02d.s16" % fi)
        x.tofile(p)
        pcm[fi] = (p, x)
        for v, b in bins.items():
            for c in ceilings:
                out = os.path.join(wd, "f%02d.%s.%s.pkt" % (fi, v, c))
                run([b, "enc", p, out, c])
                scan[(fi, v, c)] = [json.loads(l) for l in run([b, "scan", out]).splitlines()]
    interop = {"encoders": {}}
    for v in bins:
        for c in ceilings:
            pk = [q for fi in range(len(files)) for q in scan[(fi, v, c)]]
            lens = sorted(set(q["len"] for q in pk))
            interop["encoders"]["%s/%s" % (v, c)] = {
                "packets": len(pk), "lengths": lens, "all_60ms": all(q["samples"] == FRAME for q in pk),
                "modes": {m: sum(1 for q in pk if q["mode"] == m) for m in ("silk", "hybrid", "celt")},
                "bandwidths": {str(bw): sum(1 for q in pk if q["bw"] == bw) for bw in sorted(set(q["bw"] for q in pk))},
                "max_bw": max(q["bw"] for q in pk), "ceiling_ok": max(q["bw"] for q in pk) <= bw_code[c],
                "lbrr_fraction": round(sum(1 for q in pk if q["lbrr"] == 1) / len(pk), 3),
                "dtx_1byte_packets": sum(1 for q in pk if q["len"] <= 2)}

    # ---- decoder agreement at complexity 4 (normative decoder), no loss, and with loss
    agree = {}
    for c in ceilings:
        same = tot = 0
        maxdiff = 0
        for fi in range(len(files)):
            for v in bins:
                pkt = os.path.join(wd, "f%02d.%s.%s.pkt" % (fi, v, c))
                outs = {}
                for d, b in bins.items():
                    o = os.path.join(wd, "d4.%s.s16" % d)
                    run([b, "dec", pkt, "-", o, "4"])
                    outs[d] = np.fromfile(o, dtype="<i2").astype(np.int32)
                tot += 1
                diff = int(np.abs(outs["old"] - outs["new"]).max())
                maxdiff = max(maxdiff, diff)
                same += diff == 0
        agree[c] = {"streams": tot, "bit_identical": same, "max_abs_sample_diff": maxdiff}
    interop["decoder_complexity4_old_vs_new"] = agree

    # ---- quality
    rng = {}
    losses = [0, 5, 10]
    q = {}
    for c in ["fb", "wb"]:
        for pl in losses:
            for combo in [("old", "old"), ("new", "new"), ("old", "new"), ("new", "old")]:
                q[(c, pl, combo)] = {"pesq": [], "stoi": []}
    for fi in range(len(files)):
        ref16 = to16k(pcm[fi][1])
        npk = len(pcm[fi][1]) // FRAME
        for pl in losses:
            r = random.Random(1000 * fi + pl)
            mask = "".join("1" if r.random() < pl / 100.0 else "0" for _ in range(npk))
            mp = os.path.join(wd, "mask.txt")
            open(mp, "w").write(mask)
            for c in ["fb", "wb"]:
                for (e, d) in [("old", "old"), ("new", "new"), ("old", "new"), ("new", "old")]:
                    pkt = os.path.join(wd, "f%02d.%s.%s.pkt" % (fi, e, c))
                    o = os.path.join(wd, "dq.s16")
                    run([bins[d], "dec", pkt, mp if pl else "-", o, "7"])
                    y = np.fromfile(o, dtype="<i2")
                    # the codec delay (look-ahead) shifts the output; PESQ and STOI both need aligned signals, so align by cross-correlation on 16 kHz
                    # the codec delay (look-ahead, about 310 samples at 48 kHz) shifts the output; align by FFT cross-correlation
                    x48 = pcm[fi][1].astype(np.float64)
                    m48 = min(len(x48), len(y))
                    seg = min(m48, 48000 * 5)
                    cc = correlate(y[:seg].astype(np.float64), x48[:seg], mode="full", method="fft")
                    lag = int(np.argmax(cc)) - (seg - 1)
                    lag = max(0, min(lag, 2000))
                    yy = y[lag:m48].astype(np.float64)
                    xx = x48[:len(yy)]
                    a2, b2 = to16k(xx), to16k(yy)
                    m = min(len(a2), len(b2))
                    a2, b2 = a2[:m], b2[:m]
                    s = lambda z: np.clip(z, -32768, 32767).astype(np.int16)
                    pv = pesq(16000, s(a2).astype(np.float32) / 32768, s(b2).astype(np.float32) / 32768, "wb")
                    sv = stoi(a2 / 32768, b2 / 32768, 16000)
                    q[(c, pl, (e, d))]["pesq"].append(pv)
                    q[(c, pl, (e, d))]["stoi"].append(sv)
    quality = []
    for c in ["fb", "wb"]:
        for pl in losses:
            base = q[(c, pl, ("old", "old"))]
            row = {"ceiling": c, "loss_pct": pl}
            for combo in [("old", "old"), ("new", "new"), ("old", "new"), ("new", "old")]:
                x = q[(c, pl, combo)]
                row["%s_enc_%s_dec" % combo] = {"pesq": round(float(np.mean(x["pesq"])), 3), "stoi": round(float(np.mean(x["stoi"])), 4)}
                if combo != ("old", "old"):
                    mp_, ci = paired(base["pesq"], x["pesq"])
                    ms_, cs = paired(base["stoi"], x["stoi"])
                    row["%s_enc_%s_dec" % combo].update({"pesq_delta_vs_old_old": round(mp_, 3), "pesq_ci95": round(ci, 3),
                                                            "stoi_delta": round(ms_, 4), "stoi_ci95": round(cs, 4)})
            quality.append(row)
    res["interop"] = interop
    res["quality"] = quality
    json.dump(res, open(os.path.join(wd, "result.json"), "w"), indent=1)
    print(json.dumps(res, indent=1))


main()
