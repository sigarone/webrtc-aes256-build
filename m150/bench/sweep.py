#!/usr/bin/env python3
"""sweep.py - encoder regression sweep: every combination of band ceiling, encoder complexity, loss hint,
bitrate and application the phones' WebRTC can put the encoder in, at actual loss 0/5/10/20 %, for
old (55513e81), unfixed (v1.6.1 as released) and new (v1.6.1 + the P4c bit-budget fix). Each variant is
decoded by its own library (complexity 4: the encoder is what is compared; decoder agreement is in compare.py).
usage: sweep.py <old> <unfixed> <new> <workdir> <corpus-list> <out.json> [--n N] [--seconds S]
"""
import json, os, random, subprocess, sys, itertools
import numpy as np
from scipy.signal import resample_poly, correlate
from pesq import pesq
from pystoi import stoi
FS, FRAME = 48000, 2880

def run(cmd, env=None):
    r = subprocess.run(cmd, capture_output=True, text=True, env=env)
    if r.returncode: raise SystemExit("failed %s\n%s" % (cmd, r.stderr[:500]))

def pcm(f, sec):
    o = subprocess.run(["ffmpeg", "-v", "error", "-i", f, "-t", str(sec), "-ar", "48000", "-ac", "1", "-f", "s16le", "-"], capture_output=True).stdout
    x = np.frombuffer(o, dtype="<i2"); return x[: len(x) // FRAME * FRAME]

def score(x, y):
    m = min(len(x), len(y)); n = min(m, 240000)
    cc = correlate(y[:n].astype(float), x[:n].astype(float), mode="full", method="fft")
    lag = max(0, min(int(np.argmax(cc)) - (n - 1), 2000))
    y = y[lag:m].astype(float); x = x[: len(y)].astype(float)
    a = resample_poly(x, 1, 3) / 32768; b = resample_poly(y, 1, 3) / 32768; k = min(len(a), len(b))
    return pesq(16000, a[:k].astype(np.float32), b[:k].astype(np.float32), "wb"), stoi(a[:k], b[:k], 16000)

def main():
    a = sys.argv[1:]
    bins = {"old": a[0], "unfixed": a[1], "new": a[2]}
    wd, lst, out = a[3], a[4], a[5]
    n = int(a[a.index("--n") + 1]) if "--n" in a else 4
    sec = int(a[a.index("--seconds") + 1]) if "--seconds" in a else 8
    os.makedirs(wd, exist_ok=True)
    files = [l.strip() for l in open(lst) if l.strip()][:n]
    sig = [pcm(f, sec) for f in files]
    for i, x in enumerate(sig): x.tofile(wd + "/s%d.s16" % i)
    # (name, ceiling, cplx, loss hint, bitrate, app)
    cases = []
    for c in ("fb", "wb", "nb"):
        for cp in (1, 10):
            for h in (10, 30):
                cases.append(("%s c%d h%d 32k voip" % (c, cp, h), c, cp, h, 32000, 0))
    for c in ("fb", "wb"):
        for br in (24000, 16000):
            cases.append(("%s c10 h30 %dk voip" % (c, br // 1000), c, 10, 30, br, 0))
        cases.append(("%s c10 h30 32k audio" % c, c, 10, 30, 32000, 1))
    res = []
    for name, c, cp, h, br, app in cases:
        env = dict(os.environ, OB_CPLX=str(cp), OB_LOSS=str(h), OB_BR=str(br), OB_APP=str(app))
        row = {"case": name, "modes": {}, "loss": {}}
        pk = {}
        for v, b in bins.items():
            pk[v] = []
            for i in range(len(sig)):
                p = wd + "/%s.%d.pkt" % (v, i)
                run([b, "enc", wd + "/s%d.s16" % i, p, c], env=env)
                sc = subprocess.run([b, "scan", p], capture_output=True, text=True).stdout.splitlines()
                pk[v].append((p, [json.loads(l) for l in sc]))
            allp = [q for _, s in pk[v] for q in s]
            row["modes"][v] = {m: sum(1 for q in allp if q["mode"] == m) for m in ("silk", "hybrid", "celt")}
            row["modes"][v]["len"] = sorted(set(q["len"] for q in allp))
        for pl in (0, 5, 10, 20):
            row["loss"][pl] = {}
            for v, b in bins.items():
                ps, ss = [], []
                for i in range(len(sig)):
                    npk = len(sig[i]) // FRAME
                    r = random.Random(7919 * i + pl)
                    open(wd + "/m.txt", "w").write("".join("1" if r.random() < pl / 100 else "0" for _ in range(npk)))
                    run([b, "dec", pk[v][i][0], wd + "/m.txt" if pl else "-", wd + "/o.s16", "4"])
                    p_, s_ = score(sig[i], np.fromfile(wd + "/o.s16", dtype="<i2"))
                    ps.append(p_); ss.append(s_)
                row["loss"][pl][v] = {"pesq": round(float(np.mean(ps)), 3), "stoi": round(float(np.mean(ss)), 3)}
        res.append(row)
        print(name, row["modes"]["new"], {pl: (row["loss"][pl]["old"]["pesq"], row["loss"][pl]["unfixed"]["pesq"], row["loss"][pl]["new"]["pesq"]) for pl in row["loss"]}, flush=True)
    json.dump(res, open(out, "w"), indent=1)

main()
