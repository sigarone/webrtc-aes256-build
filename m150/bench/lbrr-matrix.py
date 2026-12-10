#!/usr/bin/env python3
"""lbrr-matrix.py - how many packets carry in-band FEC (LBRR) per coded mode and per packet-loss hint, with the apps' wire
policy (48 kHz mono, 60 ms, VOIP, 32 kbit/s CBR, FEC on, DTX off, complexity 9) and a synthetic speech-like signal.
The hint is OPUS_SET_PACKET_LOSS_PERC, the number the loss-protection policy sw3 (P19) chooses: 0 on a clean call, 3 on a
lossy one (the floor policy before it used 10..20). One line per (max band, hint): packets and LBRR packets per mode.
usage: lbrr-matrix.py <opusbench> <workdir> <out.json>
"""
import json, os, subprocess, sys
import numpy as np

FS, FRAME = 48000, 2880


def run(cmd, env=None):
    r = subprocess.run(cmd, capture_output=True, text=True, env=env)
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
    x = form * env + rng.randn(n) * 0.15 * np.clip(np.sin(2 * np.pi * 1.1 * t + 1.0), 0, None)
    return (x / np.abs(x).max() * 9000).astype("<i2")


def main():
    b, wd, out = sys.argv[1:4]
    os.makedirs(wd, exist_ok=True)
    pcm = os.path.join(wd, "speech.s16")
    x = synth(30, 1)
    x[: (len(x) // FRAME) * FRAME].tofile(pcm)
    rows = []
    print("%-4s %5s | %-26s | %-26s | %-26s" % ("band", "hint", "silk  pkts/lbrr", "hybrid pkts/lbrr", "celt pkts/lbrr"))
    for band in ("fb", "swb", "wb", "nb"):
        for hint in (0, 1, 2, 3, 5, 10, 20):
            env = dict(os.environ, OB_LOSS=str(hint))
            pk = os.path.join(wd, "p.pkt")
            run([b, "enc", pcm, pk, band], env)
            sc = [json.loads(l) for l in run([b, "scan", pk]).splitlines()]
            row = {"band": band, "hint": hint}
            for m in ("silk", "hybrid", "celt"):
                q = [s for s in sc if s["mode"] == m]
                row[m] = {"packets": len(q), "lbrr": sum(1 for s in q if s["lbrr"] == 1)}
            rows.append(row)
            print("%-4s %5d | %-26s | %-26s | %-26s" % (band, hint, "%d/%d" % (row["silk"]["packets"], row["silk"]["lbrr"]),
                  "%d/%d" % (row["hybrid"]["packets"], row["hybrid"]["lbrr"]), "%d/%d" % (row["celt"]["packets"], row["celt"]["lbrr"])))
    json.dump(rows, open(out, "w"), indent=1)


main()
