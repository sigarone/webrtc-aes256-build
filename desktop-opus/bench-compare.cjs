#!/usr/bin/env node
// bench-compare.cjs - the new desktop-opus addon (x86 SIMD with run-time detection) against the previous release
// (plain C), loaded side by side in ONE process on the same CPU, with the phones' wire policy (48 kHz mono, 60 ms,
// VOIP, 32 kbit/s CBR, in-band FEC, 10 % loss assumption, encoder complexity 9, decoder complexity 7 = NoLACE + deep PLC):
//   - encode the same synthetic speech-like signal with both: packets identical (bytes) or not, CPU per 60 ms frame;
//   - decode the previous addon's packets with both decoders, clean and with 10 % lost packets (concealed by deep PLC):
//     PCM difference (max |diff|, SNR of the difference), CPU per 60 ms frame for decode and for concealment;
//   - the arch the new addon picked (x86Arch: 3 = SSE4.1, 4 = AVX2).
// Gate: the clean decode of the two agrees to 50 dB SNR-of-difference (float reassociation only); the concealed decode
// is as close to the original as the previous addon's (1 dB); the new addon must report an x86 arch. usage: node bench-compare.cjs <old.node> <new.node> <out.json>
'use strict';
const fs = require('node:fs');
const [, , oldPath, newPath, outPath] = process.argv;
if (!oldPath || !newPath || !outPath) { console.error('usage: node bench-compare.cjs <old.node> <new.node> <out.json>'); process.exit(2); }
const A = { old: require(require('node:path').resolve(oldPath)), new: require(require('node:path').resolve(newPath)) };
const FS = 48000, FRAME = 2880;

function synth(seconds) {            // deterministic voiced-speech-like signal
  const n = FS * seconds, x = new Int16Array(n);
  let ph = 0, seed = 12345;
  const rnd = () => { seed = (seed * 1664525 + 1013904223) >>> 0; return seed / 4294967296 - 0.5; };
  for (let i = 0; i < n; i++) {
    const t = i / FS;
    const f0 = 110 + 40 * Math.sin(2 * Math.PI * 0.35 * t) + 15 * Math.sin(2 * Math.PI * 1.7 * t);
    ph += 2 * Math.PI * f0 / FS;
    let s = 0;
    for (let k = 1; k < 30; k++) s += Math.sin(k * ph) / k * (k < 8 ? 1 : 0.5);
    const env = Math.pow(Math.max(Math.sin(2 * Math.PI * 3.2 * t), 0), 0.7);
    x[i] = Math.round((s * env * 4000) + rnd() * 600 * Math.max(Math.sin(2 * Math.PI * 1.1 * t + 1), 0));
  }
  return x;
}
function mkEnc(b) {
  const e = new b.Encoder({ channels: 1, sample_rate: 48000, application: 'voip' });
  for (const [c, v] of [[4002, 32000], [4006, 0], [4010, 9], [4012, 1], [4014, 10], [4016, 0], [4040, 5006]]) e.ctl(c, v);
  return e;
}
function mkDec(b) { return new b.Decoder({ channels: 1, sample_rate: 48000, complexity: 7 }); }
const med = (a) => { const s = [...a].sort((p, q) => p - q); return s[Math.floor(s.length / 2)]; };
const us = (t0, t1) => Number(t1 - t0) / 1000;
const pcm = synth(20), nf = Math.floor(pcm.length / FRAME);

const res = { node: process.version, arch: process.arch, info: { old: A.old.buildInfo(), new: A.new.buildInfo() } };

// ---- encode: same input, both encoders, packets compared; timing interleaved over 5 rounds
const packets = { old: [], new: [] }, tEnc = { old: [], new: [] };
for (let round = 0; round < 5; round++) {
  for (const v of ['old', 'new']) {
    const e = mkEnc(A[v]);
    for (let i = 0; i < nf; i++) {
      const frame = pcm.subarray(i * FRAME, (i + 1) * FRAME);
      const t0 = process.hrtime.bigint();
      const p = e.encode(frame);
      const t1 = process.hrtime.bigint();
      tEnc[v].push(us(t0, t1));
      if (round === 0) packets[v].push(Buffer.from(p));
    }
  }
}
let same = 0, sameLen = 0;
for (let i = 0; i < nf; i++) { if (packets.old[i].equals(packets.new[i])) same++; if (packets.old[i].length === packets.new[i].length) sameLen++; }
res.encode = { frames: nf, identical_packets: same, same_length_packets: sameLen, us_per_60ms_frame: { old_median: +med(tEnc.old).toFixed(1), new_median: +med(tEnc.new).toFixed(1) } };
res.encode.delta_pct = +(100 * (res.encode.us_per_60ms_frame.new_median - res.encode.us_per_60ms_frame.old_median) / res.encode.us_per_60ms_frame.old_median).toFixed(1);

// ---- decode the OLD packets with both decoders: clean and with 10 % loss
let seed = 7; const lostAt = new Set();
for (let i = 0; i < nf; i++) { seed = (seed * 1664525 + 1013904223) >>> 0; if (seed / 4294967296 < 0.1 && i > 2) lostAt.add(i); }
function decodeAll(b, mask, timing) {
  const d = mkDec(b), out = [];
  for (let i = 0; i < nf; i++) {
    const t0 = process.hrtime.bigint();
    const o = mask.has(i) ? d.decodePlc(FRAME) : d.decode(packets.old[i]);
    const t1 = process.hrtime.bigint();
    if (timing) (mask.has(i) ? timing.plc : timing.dec).push(us(t0, t1));
    out.push(new Int16Array(o.buffer.slice(o.byteOffset, o.byteOffset + o.byteLength)));
  }
  return out;
}
function compare(a, b) {
  let maxd = 0, es = 0, ee = 0, ident = 0, tot = 0;
  for (let i = 0; i < a.length; i++) for (let j = 0; j < a[i].length; j++) {
    const x = a[i][j], y = b[i][j], d = x - y;
    if (Math.abs(d) > maxd) maxd = Math.abs(d);
    es += x * x; ee += d * d; tot++; if (d === 0) ident++;
  }
  return { samples: tot, max_abs_diff: maxd, identical_pct: +(100 * ident / tot).toFixed(2), snr_of_difference_db: ee === 0 ? 180 : +(10 * Math.log10(es / ee)).toFixed(1) };
}
res.decode = {};
// SNR of a decode against the ORIGINAL signal (lag found once on the clean decode of the old addon): concealed audio is
// synthesised by a recurrent network, so two builds' float rounding can drift apart sample by sample while both stay
// equally close to the original; this is what tells.
function flat(out) { const n = out.length * FRAME, r = new Int16Array(n); out.forEach((o, i) => r.set(o, i * FRAME)); return r; }
function bestLag(dec) {
  let best = -1e30, lag = 0;
  const lo = 2 * FS, hi = 5 * FS;
  for (let L = 0; L <= 1200; L += 1) {
    let c = 0; for (let i = lo; i < hi; i += 3) c += pcm[i] * dec[i + L];
    if (c > best) { best = c; lag = L; }
  }
  return lag;
}
function snrVsOriginal(dec, lag) {
  let es = 0, ee = 0; const n = Math.min(pcm.length, dec.length - lag);
  for (let i = FS; i < n; i++) { const d = pcm[i] - dec[i + lag]; es += pcm[i] * pcm[i]; ee += d * d; }
  return +(10 * Math.log10(es / ee)).toFixed(2);
}
const tDec = { old: { dec: [], plc: [] }, new: { dec: [], plc: [] } };
for (const [name, mask] of [['clean', new Set()], ['loss10', lostAt]]) {
  const o = decodeAll(A.old, mask, null), n = decodeAll(A.new, mask, null);
  res.decode[name] = compare(o, n);
  const fo = flat(o), fn = flat(n);
  if (res.lag === undefined) res.lag = bestLag(fo);
  res.decode[name].snr_vs_original_db = { old: snrVsOriginal(fo, res.lag), new: snrVsOriginal(fn, res.lag) };
}
for (let round = 0; round < 5; round++) for (const v of ['old', 'new']) decodeAll(A[v], lostAt, tDec[v]);
res.decode.us_per_60ms_frame = {
  decode_old_median: +med(tDec.old.dec).toFixed(1), decode_new_median: +med(tDec.new.dec).toFixed(1),
  conceal_old_median: +med(tDec.old.plc).toFixed(1), conceal_new_median: +med(tDec.new.plc).toFixed(1),
};
const u = res.decode.us_per_60ms_frame;
res.decode.delta_pct = { decode: +(100 * (u.decode_new_median - u.decode_old_median) / u.decode_old_median).toFixed(1), conceal: +(100 * (u.conceal_new_median - u.conceal_old_median) / u.conceal_old_median).toFixed(1) };

fs.writeFileSync(outPath, JSON.stringify(res, null, 1));
console.log(JSON.stringify(res, null, 1));
let bad = [];
// clean decode: the two builds must agree to float rounding (50 dB); concealed audio is recurrent-net synthesis, so
// there the gate is that the new build is as close to the original as the old one (within 1 dB), not sample-equal.
if (res.decode.clean.snr_of_difference_db < 50) bad.push('clean decode SNR of difference ' + res.decode.clean.snr_of_difference_db + ' dB < 50');
for (const k of ['clean', 'loss10']) { const s = res.decode[k].snr_vs_original_db; if (s.new < s.old - 1) bad.push('decode ' + k + ' is ' + (s.old - s.new).toFixed(2) + ' dB further from the original than the previous addon'); }
if (res.info.new.x86Arch === undefined) bad.push('new addon reports no x86Arch (RTCD not compiled in)');
if (bad.length) { console.error('FAIL: ' + bad.join('; ')); process.exit(1); }
