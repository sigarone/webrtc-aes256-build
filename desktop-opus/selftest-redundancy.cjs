// selftest-redundancy.cjs - deep redundancy and hostile-argument self-test of the desktop-opus addon.
// Runs the same way under Node and inside Electron (build-desktop-opus.yml), and under a sanitizer build on a
// Linux host. It does NOT replace the existing inline self-tests of the workflow; it adds to them.
//
// usage: node selftest-redundancy.cjs [<dir with index.cjs>]      exit 0 all checks passed | 1 a check failed
// as a module: require('./selftest-redundancy.cjs').runAll(opus) -> { checks, failed }
'use strict';

const path = require('node:path');
const fs = require('node:fs');

function runAll(opus, log = console.log) {
  let checks = 0;
  let failed = 0;
  const check = (cond, what) => {
    checks++;
    if (!cond) {
      failed++;
      log('FAIL ' + what);
    }
  };
  const throwsType = (fn, ctor, what) => {
    checks++;
    try {
      fn();
      failed++;
      log('FAIL (no throw) ' + what);
    } catch (e) {
      if (!(e instanceof ctor)) {
        failed++;
        log('FAIL (' + (e && e.constructor && e.constructor.name) + ' instead of ' + ctor.name + ') ' + what);
      }
    }
  };
  const FS = 2880; // 60 ms at 48 kHz

  // ---------------------------------------------------------------- build facts
  const info = opus.buildInfo();
  log('build facts: ' + JSON.stringify(info));
  check(info.redundancyCompiled === true, 'redundancyCompiled');
  check(info.deepPlcCompiled === true && info.osceCompiled === true, 'deep PLC and OSCE still compiled');
  check(typeof info.kernel === 'string' && info.kernel.length > 0, 'kernel name');
  check(/^libopus 1\.6\.1/.test(info.version), 'library version ' + info.version);
  if (process.arch === 'x64') {
    check(info.kernel !== 'c' && info.kernel !== 'unknown', 'x64 runs a SIMD kernel, got ' + info.kernel);
    let avx2 = null;
    try {
      if (process.platform === 'linux') avx2 = /\bavx2\b/.test(fs.readFileSync('/proc/cpuinfo', 'latin1'));
    } catch (e) { /* no cpuinfo */ }
    if (avx2 === true) check(info.kernel === 'avx2', 'CPU has AVX2, kernel is ' + info.kernel);
  }
  // Existing surface unchanged.
  for (const k of ['Encoder', 'Decoder', 'buildInfo', 'REQ', 'BANDWIDTH', 'SIGNAL', 'FRAME_DURATION']) {
    check(k in opus, 'export ' + k);
  }
  check(opus.REQ.SET_DRED_DURATION === 4050 && opus.REQ.GET_DRED_DURATION === 4051, 'REQ DRED');

  // ---------------------------------------------------------------- signal
  let seed = 12345;
  const rnd = () => { seed = (seed * 1664525 + 1013904223) >>> 0; return seed / 4294967296; };
  const voiced = (n, s0) => {
    const out = new Int16Array(n);
    let ph = 0;
    for (let i = 0; i < n; i++) {
      const f0 = 120 + 40 * Math.sin(2 * Math.PI * 0.7 * i / 48000 + s0);
      ph += 2 * Math.PI * f0 / 48000;
      const env = 0.5 + 0.5 * Math.sin(2 * Math.PI * 3.1 * i / 48000);
      let v = 0;
      for (let h = 1; h <= 12; h++) v += Math.sin(h * ph) / h;
      out[i] = Math.round(v * env * 5000 + (rnd() * 400 - 200));
    }
    return out;
  };
  const pcm16 = (buf) => new Int16Array(buf.buffer.slice(buf.byteOffset, buf.byteOffset + buf.length));

  // ---------------------------------------------------------------- encoder redundancy
  const mkEnc = (dred) => {
    const e = new opus.Encoder({ channels: 1, sample_rate: 48000, application: 'voip' });
    e.bitrate = 32000;
    e.vbr = false;
    e.complexity = 10;
    e.packet_loss = 10;
    e.inband_fec = false;
    e.signal = 'voice';
    e.expert_frame_duration = 60;
    if (dred !== undefined) e.redundancy = dred;
    return e;
  };
  {
    const e = mkEnc();
    check(e.redundancy === 0, 'redundancy is off by default');
    e.redundancy = 100;
    check(e.redundancy === 100, 'redundancy 100');
    check(e._e.setRedundancy(0) === 0 && e._e.getRedundancy() === 0, 'native set/get');
    check(e.ctl(opus.REQ.GET_DRED_DURATION) === 0, 'generic ctl reads the same value');
    for (const bad of [-1, 101, 1.5, NaN, Infinity, -Infinity, 1e20, -1e20, 2 ** 31, 2 ** 32 + 5]) {
      throwsType(() => { e.redundancy = bad; }, RangeError, 'redundancy = ' + bad);
    }
    for (const bad of ['5', null, undefined, {}, [], true, 5n, Symbol('x'), () => 5]) {
      throwsType(() => { e._e.setRedundancy(bad); }, TypeError, 'setRedundancy(' + String(typeof bad) + ')');
    }
    throwsType(() => { e._e.setRedundancy(); }, TypeError, 'setRedundancy()');
    check(e.redundancy === 0, 'hostile arguments changed nothing');
  }

  // ---------------------------------------------------------------- phone profile, loss recovery
  const N = 70;
  const sig = voiced(FS * N, 21);
  const enc = mkEnc(100);
  const packets = [];
  for (let i = 0; i < N; i++) packets.push(Buffer.from(enc.encode(sig.subarray(i * FS, (i + 1) * FS))));
  check(packets.every((p) => p.length === 240), 'CBR 32 kbit/s at 60 ms is 240 bytes with redundancy 100');

  const LOST = [40, 41, 42];
  const CARRIER = 43;
  const LAST = 56;
  const run = (mode, complexity) => {
    const d = new opus.Decoder({ channels: 1, sample_rate: 48000, complexity });
    const frames = [];
    for (let i = 0; i <= LAST; i++) {
      if (LOST.includes(i)) {
        if (mode === 'conceal') frames.push(pcm16(d.decodePlc(FS)));
        continue;
      }
      if (i === CARRIER && mode === 'recover') {
        const reach = d.offerRedundancy(packets[i]);
        check(reach >= 3 * FS, 'the offer reaches at least 3 frames back: ' + reach);
        check(d.recoverableFrames(FS) >= 3 && d.recoverableFrames(FS) <= 16, 'recoverableFrames ' + d.recoverableFrames(FS));
        for (let k = LOST.length; k >= 1; k--) {
          const b = d.decodeRecovered(k, FS);
          check(b.length === FS * 2, 'recovered frame is 2880 samples');
          frames.push(pcm16(b));
        }
      }
      const out = pcm16(d.decode(packets[i]));
      check(out.length === FS, 'decode gives 2880 samples');
      frames.push(out);
    }
    return { d, pcm: Int16Array.from({ length: frames.length * FS }, (_, j) => frames[Math.floor(j / FS)][j % FS]) };
  };
  const errAgainstOriginal = (decoded) => {
    // The decoded stream lags the input by the codec delay, and a waveform comparison needs that lag to the
    // sample: best lag 0..720 in steps of 1, chosen per frame (as the C++ smoke does), summed over the gap.
    let es = 0;
    let ee = 0;
    for (const f of LOST) {
      const from = f * FS;
      for (let i = from; i < from + FS; i++) es += sig[i] * sig[i];
      let best = Infinity;
      for (let lag = 0; lag <= 720; lag++) {
        let e2 = 0;
        for (let i = from; i < from + FS; i++) {
          const x = decoded[i + lag];
          const d = sig[i] - (x === undefined ? 0 : x);
          e2 += d * d;
        }
        if (e2 < best) best = e2;
      }
      ee += best;
    }
    return ee / es;
  };
  const rec = run('recover', 5);
  const classic = run('conceal', 0); // classic concealment
  const deep = run('conceal', 5); // deep PLC concealment
  const eRec = errAgainstOriginal(rec.pcm);
  const eClassic = errAgainstOriginal(classic.pcm);
  const eDeep = errAgainstOriginal(deep.pcm);
  log('loss of 3 frames: error vs the original (share of signal energy): recovered ' + eRec.toFixed(3) +
      ', classic concealment ' + eClassic.toFixed(3) + ', deep concealment ' + eDeep.toFixed(3));
  check(eRec < eClassic, 'recovered is closer to the original than classic concealment');
  check(eRec < 0.9, 'recovered carries the signal (error ' + eRec.toFixed(3) + ' < 0.9)');
  check(rec.pcm.length === (LAST + 1) * FS, 'the recovered stream is complete');
  // The offer is reusable for another size and is cleared by reset and by clearRedundancy.
  {
    const d = rec.d;
    check(d.offerRedundancy(packets[CARRIER]) > 0, 're-offer');
    check(d.recoverableFrames(960) >= 9, 'frames of 20 ms: ' + d.recoverableFrames(960));
    check(d.decodeRecovered(1, 960).length === 960 * 2, 'a 20 ms frame from the same offer');
    d.clearRedundancy();
    check(d.recoverableFrames(FS) === 0, 'cleared by clearRedundancy');
    check(d.offerRedundancy(packets[CARRIER]) > 0, 'offer again');
    d.reset();
    check(d.recoverableFrames(FS) === 0, 'cleared by reset');
    throwsType(() => d.decodeRecovered(1, FS), RangeError, 'decodeRecovered after reset');
  }
  // A packet without redundancy.
  {
    const e0 = mkEnc(0);
    const p0 = Buffer.from(e0.encode(sig.subarray(0, FS)));
    const d = new opus.Decoder({ channels: 1, sample_rate: 48000 });
    check(d.offerRedundancy(p0) === 0, 'no redundancy in the packet gives reach 0');
    check(d.recoverableFrames(FS) === 0, 'and nothing recoverable');
    throwsType(() => d.decodeRecovered(1, FS), RangeError, 'decodeRecovered with nothing offered');
  }
  // Another rate and two channels.
  {
    const e = new opus.Encoder({ channels: 2, sample_rate: 16000, application: 'voip' });
    e.bitrate = 40000; e.vbr = false; e.packet_loss = 10; e.redundancy = 100; e.expert_frame_duration = 20;
    const st = new Int16Array(320 * 2 * 20);
    for (let i = 0; i < st.length; i++) st[i] = Math.round(4000 * Math.sin(i / 17) + (rnd() * 200 - 100));
    const pk = [];
    for (let i = 0; i < 20; i++) pk.push(Buffer.from(e.encode(st.subarray(i * 640, (i + 1) * 640))));
    const d = new opus.Decoder({ channels: 2, sample_rate: 16000 });
    for (let i = 0; i < 15; i++) d.decode(pk[i]);
    const reach = d.offerRedundancy(pk[18]);
    check(reach > 0 && reach <= 16000, 'stereo 16 kHz: reach ' + reach);
    const n = d.recoverableFrames(320);
    check(n >= 2, 'stereo 16 kHz: recoverable ' + n);
    check(d.decodeRecovered(2, 320).length === 320 * 2 * 2, 'stereo 16 kHz: recovered frame is 320 samples x 2 channels');
    throwsType(() => d.decodeRecovered(1, 1921), RangeError, 'frame over 120 ms at 16 kHz');
  }

  // ---------------------------------------------------------------- hostile arguments
  {
    const d = new opus.Decoder({ channels: 1, sample_rate: 48000 });
    // wrong types
    for (const bad of [undefined, null, 5, 'abc', {}, [], [1, 2, 3], new ArrayBuffer(16), new DataView(new ArrayBuffer(16)),
      5n, Symbol('s'), () => 1, true]) {
      throwsType(() => d.offerRedundancy(bad), TypeError, 'offerRedundancy(' + (bad === null ? 'null' : typeof bad) + ')');
    }
    throwsType(() => d.offerRedundancy(), TypeError, 'offerRedundancy()');
    // sizes and views
    check(d.offerRedundancy(new Uint8Array(0)) === -1, 'empty packet is -1');
    check(d.offerRedundancy(Buffer.alloc(61441)) === -1, 'oversized packet is -1');
    check(typeof d.offerRedundancy(Buffer.alloc(61440)) === 'number', 'packet at the limit is answered');
    check(typeof d.offerRedundancy(Buffer.alloc(1)) === 'number', 'one byte is answered');
    {
      const a = new Uint8Array(1000);
      const ab = a.buffer;
      let detached = false;
      try { structuredClone(ab, { transfer: [ab] }); detached = ab.byteLength === 0; } catch (e) { /* no structuredClone */ }
      if (detached) check(d.offerRedundancy(a) === -1, 'detached buffer is an empty packet');
      else log('note: could not detach a buffer here; detached case not exercised');
    }
    for (const view of [new Int16Array(300), new Float32Array(200), new Uint32Array(100), new Float64Array(64),
      new Uint8Array(new ArrayBuffer(400), 3, 100), new Int16Array(new ArrayBuffer(400), 6, 50), Buffer.from(packets[CARRIER].subarray(1))]) {
      check(typeof d.offerRedundancy(view) === 'number', 'view ' + view.constructor.name + ' read as bytes');
    }
    // the real packet at every length, and with flipped bits
    const real = packets[CARRIER];
    let fuzz = 0;
    for (let cut = 1; cut <= real.length; cut++) {
      const r = d.offerRedundancy(real.subarray(0, cut));
      check(typeof r === 'number', 'cut ' + cut);
      const fr = d.recoverableFrames(FS);
      check(fr >= 0 && fr <= 16, 'recoverable in bounds after cut ' + cut);
      if (fr > 0) {
        try { d.decodeRecovered(1 + Math.floor(rnd() * fr), FS); } catch (e) { check(e instanceof Error, 'an Error only'); }
      }
      fuzz++;
    }
    for (let it = 0; it < 3000; it++) {
      const m = Buffer.from(real);
      const flips = 1 + Math.floor(rnd() * 4);
      for (let f = 0; f < flips; f++) m[Math.floor(rnd() * m.length)] ^= 1 << Math.floor(rnd() * 8);
      const r = d.offerRedundancy(m);
      check(Number.isInteger(r) && r <= 48000, 'offer result in bounds');
      const fr = d.recoverableFrames(FS);
      check(fr >= 0 && fr <= 16, 'recoverable in bounds');
      if (fr > 0) {
        try {
          const b = d.decodeRecovered(1 + Math.floor(rnd() * fr), FS);
          check(b.length === FS * 2, 'hostile recovered frame is a whole frame');
        } catch (e) { check(e instanceof Error, 'an Error only'); }
      }
      fuzz++;
    }
    for (let it = 0; it < 2000; it++) {
      const g = Buffer.alloc(1 + Math.floor(rnd() * 1400));
      for (let i = 0; i < g.length; i++) g[i] = Math.floor(rnd() * 256);
      if (rnd() < 0.3) g[0] &= 0x7f;
      const r = d.offerRedundancy(g);
      check(Number.isInteger(r), 'garbage offer');
      const fr = d.recoverableFrames(FS);
      if (fr > 0) {
        try { d.decodeRecovered(1 + Math.floor(rnd() * fr), FS); } catch (e) { check(e instanceof Error, 'an Error only'); }
      }
      try { d.decode(g); } catch (e) { check(e instanceof Error, 'an Error only'); }
      fuzz++;
    }
    log('hostile offers: ' + fuzz);

    // recoverableFrames with anything
    for (const bad of [undefined, null, '2880', {}, [], 5n, Symbol('s'), true]) {
      throwsType(() => d.recoverableFrames(bad), TypeError, 'recoverableFrames(' + (bad === null ? 'null' : typeof bad) + ')');
    }
    throwsType(() => d.recoverableFrames(), TypeError, 'recoverableFrames()');
    for (const n of [NaN, Infinity, -Infinity, -1, 0, 0.5, 1.5, 1e9, 2 ** 31, 2 ** 53, 5761, -1e300]) {
      check(d.recoverableFrames(n) === 0, 'recoverableFrames(' + n + ') is 0');
    }
    // decodeRecovered with anything
    check(d.offerRedundancy(real) > 0, 'offer for the argument tests');
    const okFrames = d.recoverableFrames(FS);
    check(okFrames >= 3, 'argument tests have an offer');
    for (const bad of [[0, FS], [17, FS], [-1, FS], [1, 0], [1, -5], [1, 1e9], [1, 5761], [NaN, FS], [1, NaN], [Infinity, FS],
      [1, Infinity], [1.5, FS], [1, 2880.5], [2 ** 32 + 1, FS], [1, 2 ** 32 + 2880], [okFrames + 1, FS]]) {
      throwsType(() => d.decodeRecovered(bad[0], bad[1]), RangeError, 'decodeRecovered(' + bad + ')');
    }
    for (const bad of [[undefined, FS], [1, undefined], ['1', FS], [1, '2880'], [null, FS], [{}, FS], [1, []], [5n, FS], [1, 5n],
      [Symbol('s'), FS], [true, FS], []]) {
      throwsType(() => d.decodeRecovered(bad[0], bad[1]), TypeError, 'decodeRecovered(' + String(bad.map((x) => typeof x)) + ')');
    }
    throwsType(() => d.decodeRecovered(1), TypeError, 'decodeRecovered(1)');
    // a valid call still works after all of that
    check(d.decodeRecovered(1, FS).length === FS * 2, 'still works after the hostile calls');
  }

  // Objects whose valueOf would run JS are never asked to: a number check comes first.
  {
    const d = new opus.Decoder({ channels: 1, sample_rate: 48000 });
    let called = 0;
    const evil = { valueOf() { called++; return 1; }, toString() { called++; return '1'; } };
    throwsType(() => d.decodeRecovered(evil, evil), TypeError, 'decodeRecovered(evil)');
    throwsType(() => d.recoverableFrames(evil), TypeError, 'recoverableFrames(evil)');
    throwsType(() => d.offerRedundancy(evil), TypeError, 'offerRedundancy(evil)');
    throwsType(() => mkEnc()._e.setRedundancy(evil), TypeError, 'setRedundancy(evil)');
    check(called === 0, 'no valueOf / toString was called');
  }

  // ---------------------------------------------------------------- generic ctl: allow-list, ranges, sweep
  {
    const ENC_SET = {
      4000: [[2048, 2049, 2051], [2050, 0, -1, 2052]], 4002: [[500, 32000, 1024000, -1000, -1], [499, 1024001, 0, -2, -999]],
      4004: [[1101, 1105], [1100, 1106]], 4006: [[0, 1], [-1, 2]], 4008: [[1101, 1105, -1000], [1100, 1106, 0]],
      4010: [[0, 10], [-1, 11]], 4012: [[0, 1, 2], [-1, 3]], 4014: [[0, 100], [-1, 101]], 4016: [[0, 1], [-1, 2]],
      4020: [[0, 1], [-1, 2]], 4022: [[1, -1000], [0, 3]], 4024: [[-1000, 3001, 3002], [3000, 3003, 0]],
      4036: [[8, 24], [7, 25]], 4040: [[5000, 5009], [4999, 5010]], 4042: [[0, 1], [-1, 2]], 4046: [[0, 1], [-1, 2]],
      4050: [[0, 100], [-1, 101]],
    };
    const ENC_GET = [4001, 4003, 4005, 4007, 4009, 4011, 4013, 4015, 4017, 4021, 4023, 4025, 4027, 4029, 4037, 4041, 4043, 4047, 4049, 4051];
    const DEC_SET = { 4010: [[0, 10], [-1, 11]], 4034: [[-32768, 32767], [-32769, 32768]], 4046: [[0, 1], [-1, 2]] };
    const DEC_GET = [4009, 4011, 4029, 4033, 4039, 4045, 4047];
    const mkE = () => new opus.Encoder({ channels: 1, sample_rate: 48000, application: 'voip' });
    const mkD = () => new opus.Decoder({ channels: 1, sample_rate: 48000 });
    const tables = [['encoder', mkE, ENC_SET, ENC_GET], ['decoder', mkD, DEC_SET, DEC_GET]];
    for (const [name, mk, SET, GET] of tables) {
      for (const [req, [okv, badv]] of Object.entries(SET)) {
        for (const v of okv) check(mk().ctl(+req, v) === 0, name + ' set ' + req + ' = ' + v + ' accepted at its edge');
        for (const v of badv) check(mk().ctl(+req, v) === -1, name + ' set ' + req + ' = ' + v + ' refused outside its range');
        check(mk().ctl(+req) === -1, name + ' set ' + req + ' without a value is refused');
        check(mk().ctl(+req, null) === -1, name + ' set ' + req + ' with null is refused');
      }
      for (const req of GET) {
        const o = mk();
        let r;
        try { r = o.ctl(req); } catch (e) { r = e; }
        check(typeof r === 'number', name + ' get ' + req + ' returns a number (' + String(r) + ')');
        // the former crash: a GET given a value
        for (const v of [0, 1, -1, 123456, 2 ** 31 - 1]) check(o.ctl(req, v) === -1, name + ' get ' + req + ' with a value is refused');
      }
      const o = mk();
      check(o.ctl(4028) === 0, name + ' reset through ctl');
      check(o.ctl(4028, 5) === -1, name + ' reset with a value is refused');
    }
    // decoder: reset through ctl keeps the construction complexity (same path as reset())
    {
      const d = new opus.Decoder({ channels: 1, sample_rate: 48000, complexity: 7 });
      d.ctl(4028);
      check(d.complexity === 7, 'decoder reset through ctl re-arms the construction complexity');
    }
    // wrong kinds of argument
    for (const bad of ['4002', undefined, null, {}, [], 5n, Symbol('s'), true, () => 1]) {
      throwsType(() => mkE().ctl(bad, 1), TypeError, 'encoder ctl(request of kind ' + (bad === null ? 'null' : typeof bad) + ')');
      throwsType(() => mkD().ctl(bad, 1), TypeError, 'decoder ctl(request of kind ' + (bad === null ? 'null' : typeof bad) + ')');
    }
    throwsType(() => mkE().ctl(), TypeError, 'encoder ctl()');
    for (const bad of ['1', {}, [], 5n, Symbol('s'), true, () => 1]) {
      throwsType(() => mkE().ctl(4010, bad), TypeError, 'encoder ctl(4010, ' + typeof bad + ')');
      throwsType(() => mkD().ctl(4010, bad), TypeError, 'decoder ctl(4010, ' + typeof bad + ')');
    }
    // the sweep: every request number 0..20000, negatives, huge and odd numbers, with arbitrary values
    const listed = (SET, GET) => new Set([...Object.keys(SET).map(Number), ...GET, 4028]);
    const reqs = [];
    for (let r = -300; r <= 20000; r++) reqs.push(r);
    reqs.push(-(2 ** 31), -(2 ** 31) - 1, 2 ** 31 - 1, 2 ** 31, 2 ** 32, 2 ** 32 + 4002, 2 ** 53, -(2 ** 53), 1e300, -1e300,
      NaN, Infinity, -Infinity, 0.5, 4002.5, -0, 4000 + 2 ** 32);
    const vals = [undefined, null, 0, 1, -1, 5006, 2 ** 31 - 1, -(2 ** 31), 2 ** 31, 2 ** 32 + 1, NaN, Infinity, -Infinity, 1e20, 0.5, 123456789];
    let calls = 0;
    let unlistedWrong = 0;
    let leaked = 0;
    for (const [name, mk, SET, GET] of tables) {
      const ok = listed(SET, GET);
      const o = mk();
      for (const r of reqs) {
        const isListed = Number.isInteger(r) && ok.has(r);
        for (const v of vals) {
          let res;
          try { res = o.ctl(r, v); } catch (e) { res = e; }
          calls++;
          if (!isListed) {
            if (res !== -1) { unlistedWrong++; if (unlistedWrong < 10) log('FAIL ' + name + ' ctl(' + r + ', ' + String(v) + ') -> ' + String(res)); }
          } else if (!(typeof res === 'number' || res instanceof Error)) {
            leaked++;
          }
        }
      }
    }
    check(unlistedWrong === 0, 'every request that is not listed returns -1 (' + unlistedWrong + ' did not, ' + calls + ' calls)');
    check(leaked === 0, 'listed requests return a number or throw an Error');
    log('ctl sweep: ' + calls + ' calls');
  }

  // ---------------------------------------------------------------- buffers of the pre-existing entry points
  {
    const enc = new opus.Encoder({ channels: 1, sample_rate: 48000, application: 'voip' });
    enc.bitrate = 32000; enc.vbr = false; enc.expert_frame_duration = 60;
    const goodPcm = voiced(FS, 3);
    const pkt = Buffer.from(enc.encode(goodPcm));
    const dec = new opus.Decoder({ channels: 1, sample_rate: 48000 });
    const sab = (n) => new SharedArrayBuffer(n);
    // shared memory: a TypeError, for every method that takes a buffer (old ones and new ones)
    throwsType(() => enc.encode(new Int16Array(sab(FS * 2))), TypeError, 'encode(Int16Array on a SharedArrayBuffer)');
    throwsType(() => enc.encode(new Uint8Array(sab(FS * 2))), TypeError, 'encode(Uint8Array on a SharedArrayBuffer)');
    throwsType(() => enc.encode(new Int16Array(sab(FS * 2), 2, 100)), TypeError, 'encode(offset view on a SharedArrayBuffer)');
    throwsType(() => dec.decode(new Uint8Array(sab(pkt.length))), TypeError, 'decode(SharedArrayBuffer view)');
    throwsType(() => dec.decodeFec(new Uint8Array(sab(pkt.length)), FS), TypeError, 'decodeFec(SharedArrayBuffer view)');
    throwsType(() => dec.offerRedundancy(new Uint8Array(sab(pkt.length))), TypeError, 'offerRedundancy(SharedArrayBuffer view)');
    // wrong types (unchanged messages and classes)
    for (const bad of [undefined, null, 5, 'x', {}, [], new ArrayBuffer(8), new DataView(new ArrayBuffer(8))]) {
      throwsType(() => enc.encode(bad), TypeError, 'encode(' + (bad === null ? 'null' : typeof bad) + ')');
      throwsType(() => dec.decode(bad), TypeError, 'decode(' + (bad === null ? 'null' : typeof bad) + ')');
      throwsType(() => dec.decodeFec(bad, FS), TypeError, 'decodeFec(' + (bad === null ? 'null' : typeof bad) + ')');
    }
    // zero length and detached: encode is an Error from libopus (no frame), decode conceals as before; no crash
    throwsType(() => enc.encode(new Int16Array(0)), Error, 'encode(empty)');
    throwsType(() => enc.encode(new Uint8Array(1)), Error, 'encode(one byte)');
    check(dec.decode(new Uint8Array(0)).length === 5760 * 2, 'decode(empty) conceals a 120 ms frame, as before');
    check(dec.decodeFec(new Uint8Array(0), 960).length === 960 * 2, 'decodeFec(empty) conceals, as before');
    {
      const a = new Int16Array(FS);
      let detached = false;
      try { structuredClone(a.buffer, { transfer: [a.buffer] }); detached = a.buffer.byteLength === 0; } catch (e) { /* none */ }
      if (detached) {
        throwsType(() => enc.encode(a), Error, 'encode(detached)');
        try { dec.decode(a); } catch (e) { check(e instanceof Error, 'decode(detached) is an Error or an answer'); }
      }
    }
    // offset views and other element types are read as bytes, never out of range
    const base = new ArrayBuffer(FS * 2 + 64);
    new Int16Array(base, 16, FS).set(goodPcm);
    check(Buffer.from(enc.encode(new Int16Array(base, 16, FS))).length === 240, 'encode(offset Int16 view)');
    check(Buffer.from(enc.encode(new Uint8Array(base, 16, FS * 2))).length === 240, 'encode(offset byte view)');
    check(Buffer.isBuffer(enc.encode(new Uint8Array(base, 17, FS * 2))), 'encode(odd-offset byte view) is read without a misaligned access');
    check(Buffer.from(enc.encode(new Float32Array(base, 16, FS / 2))).length > 0, 'encode(Float32Array view) read as bytes');
    const pb = new ArrayBuffer(pkt.length + 20);
    new Uint8Array(pb, 7, pkt.length).set(pkt);
    check(dec.decode(new Uint8Array(pb, 7, pkt.length)).length === FS * 2, 'decode(offset view)');
    check(dec.decodeFec(new Uint8Array(pb, 7, pkt.length), FS).length === FS * 2, 'decodeFec(offset view)');
    // the packet limit of the stand-alone codec is 61440 bytes; one more is refused; packets over the old 4000 bytes work
    throwsType(() => dec.decode(Buffer.alloc(61441)), RangeError, 'decode(61441 bytes)');
    throwsType(() => dec.decodeFec(Buffer.alloc(61441), FS), RangeError, 'decodeFec(61441 bytes)');
    for (const n of [1, 2, 4000, 4001, 61439, 61440]) {
      const g = Buffer.alloc(n, 0x5a);
      let r;
      try { r = dec.decode(g); } catch (e) { r = e; }
      check(r instanceof Error || Buffer.isBuffer(r), 'decode(' + n + ' bytes of filler) is an answer or an Error');
    }
    {
      const e2 = new opus.Encoder({ channels: 1, sample_rate: 48000, application: 'audio' });
      e2.bitrate = 510000; e2.vbr = false; e2.expert_frame_duration = 120;
      const big = Int16Array.from({ length: 5760 }, (_, i) => Math.round(8000 * Math.sin(i / 7) + (rnd() * 6000 - 3000)));
      const p2 = Buffer.from(e2.encode(big));
      log('120 ms at the top bitrate: ' + p2.length + ' bytes');
      check(p2.length > 4000, 'encode returns a packet over the old 4000-byte limit (' + p2.length + ')');
      const d2 = new opus.Decoder({ channels: 1, sample_rate: 48000 });
      check(d2.decode(p2).length === 5760 * 2, 'decode takes a packet over 4000 bytes');
    }
  }

  // Many objects: create, use, drop (the sanitizer build is the judge of leaks and overruns).
  for (let i = 0; i < 200; i++) {
    const d = new opus.Decoder({ channels: 1 + (i % 2), sample_rate: i % 3 === 0 ? 16000 : 48000 });
    d.offerRedundancy(packets[CARRIER]);
    d.recoverableFrames(960);
    const e = mkEnc(i % 101);
    check(e.redundancy === i % 101, 'redundancy round trip ' + i);
  }
  global.gc && global.gc();

  return { checks, failed };
}

module.exports = { runAll };

if (require.main === module) {
  const dir = path.resolve(process.argv[2] || __dirname);
  const opus = require(path.join(dir, 'index.cjs'));
  const r = runAll(opus);
  console.log('selftest-redundancy: ' + r.checks + ' checks, ' + r.failed + ' failed');
  process.exit(r.failed ? 1 : 0);
}
