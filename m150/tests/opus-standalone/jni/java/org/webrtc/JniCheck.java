package org.webrtc;

import java.util.Arrays;
import java.util.Random;

/** Runs the Java classes and the JNI code of the stand-alone codec in a real JVM (-Xcheck:jni). */
public class JniCheck {
  static int checks, failed;

  static void check(boolean c, String what) {
    checks++;
    if (!c) {
      failed++;
      System.out.println("FAIL " + what);
    }
  }

  static short[] signal(int n, int seed) {
    Random r = new Random(seed);
    short[] s = new short[n];
    double ph = 0;
    for (int i = 0; i < n; i++) {
      double f0 = 120 + 40 * Math.sin(2 * Math.PI * 0.7 * i / 48000.0 + seed);
      ph += 2 * Math.PI * f0 / 48000.0;
      double env = 0.5 + 0.5 * Math.sin(2 * Math.PI * 3.1 * i / 48000.0);
      double v = 0;
      for (int h = 1; h <= 12; h++) v += Math.sin(h * ph) / h;
      s[i] = (short) (v * env * 5000 + r.nextInt(400) - 200);
    }
    return s;
  }

  static StandaloneOpusEncoder phoneEncoder(int dred) {
    StandaloneOpusEncoder e = StandaloneOpusEncoder.create(
        48000, 1, StandaloneOpus.APPLICATION_VOIP, 0);
    check(e.setBitrate(32000) == 0, "bitrate");
    check(e.setVbr(false) == 0, "vbr");
    check(e.setVbrConstraint(false) == 0, "constraint");
    check(e.setComplexity(10) == 0, "complexity");
    check(e.setSignal(StandaloneOpus.SIGNAL_VOICE) == 0, "signal");
    check(e.setMaxBandwidth(StandaloneOpus.BANDWIDTH_FULLBAND) == 0, "maxbw");
    check(e.setDtx(false) == 0, "dtx");
    check(e.setInbandFec(false) == 0, "fec");
    check(e.setPacketLossPercent(10) == 0, "loss");
    check(e.setLsbDepth(16) == 0, "lsb");
    check(e.setExpertFrameDuration(StandaloneOpus.FRAME_DURATION_60_MS) == 0, "frame");
    if (dred > 0) check(e.setDredDuration(dred) == 0, "dred");
    return e;
  }

  public static void main(String[] args) throws Exception {
    // Before the library is loaded: loud failure.
    try {
      StandaloneOpusEncoder.create(48000, 1, StandaloneOpus.APPLICATION_VOIP, 0);
      check(false, "create before load must throw");
    } catch (StandaloneOpusException ex) {
      check(ex.code() == StandaloneOpus.ERROR_INVALID_STATE, "code before load");
    }
    check(!StandaloneOpus.isNativeLibraryLoaded(), "not loaded yet");
    StandaloneOpus.loadNativeLibrary();
    StandaloneOpus.loadNativeLibrary();  // idempotent
    check(StandaloneOpus.isNativeLibraryLoaded(), "loaded");
    System.out.println("build: " + StandaloneOpus.buildInfo());
    check(StandaloneOpus.version().startsWith("libopus"), "version");
    check(StandaloneOpus.isRedundancyCompiled(), "redundancy compiled");
    check(StandaloneOpus.buildInfo().contains("redundancy=1"), "build info");

    // Creation errors are exceptions with the code.
    int[][] bad = {{44100, 1}, {48000, 3}, {48000, 0}, {-1, 1}};
    for (int[] b : bad) {
      try {
        StandaloneOpusEncoder.create(b[0], b[1], StandaloneOpus.APPLICATION_VOIP, 0);
        check(false, "bad create " + b[0]);
      } catch (StandaloneOpusException ex) {
        check(ex.code() == StandaloneOpus.ERROR_BAD_ARG, "bad create code " + ex.code());
      }
    }
    try {
      StandaloneOpusDecoder.create(48000, 2 + 1, 0);
      check(false, "bad decoder");
    } catch (StandaloneOpusException ex) {
      check(ex.code() == StandaloneOpus.ERROR_BAD_ARG, "bad decoder code");
    }
    try {
      StandaloneOpusEncoder.create(48000, 1, 1234, 0);
      check(false, "bad application");
    } catch (StandaloneOpusException ex) {
      check(ex.code() == StandaloneOpus.ERROR_BAD_ARG, "bad application code");
    }

    // Phone profile: 60 ms, 32 kbit/s CBR = 240 bytes, with and without redundancy.
    final int fs = 2880, frames = 90;
    short[] sig = signal(fs * frames, 5);
    byte[][] packets = new byte[frames][];
    for (int dred : new int[] {0, 100}) {
      try (StandaloneOpusEncoder e = phoneEncoder(dred)) {
        byte[] out = new byte[4000];
        for (int i = 0; i < frames; i++) {
          int n = e.encode(sig, i * fs, fs, out, 0, 4000);
          check(n == 240, "cbr size " + n);
          if (dred > 0) packets[i] = Arrays.copyOf(out, n);
        }
        int[] v = new int[1];
        check(e.getCtl(StandaloneOpus.CTL_GET_BITRATE, v) == 0 && v[0] == 32000, "get bitrate");
        check(e.getCtl(StandaloneOpus.CTL_GET_DRED_DURATION, v) == 0 && v[0] == dred, "get dred");
        check(e.getCtl(StandaloneOpus.CTL_GET_BITRATE, null) == StandaloneOpus.ERROR_BAD_ARG, "null out");
        check(e.getCtl(StandaloneOpus.CTL_GET_BITRATE, new int[0]) == StandaloneOpus.ERROR_BAD_ARG, "empty out");
        check(e.setCtl(4028, 0) == StandaloneOpus.ERROR_UNIMPLEMENTED, "final range not allowed");
        check(e.setCtl(StandaloneOpus.CTL_SET_COMPLEXITY, 99) < 0, "range error");
        // Argument errors: nothing written, no crash.
        check(e.encode(null, 0, fs, out, 0, 4000) == StandaloneOpus.ERROR_BAD_ARG, "null pcm");
        check(e.encode(sig, 0, fs, null, 0, 4000) == StandaloneOpus.ERROR_BAD_ARG, "null out");
        check(e.encode(sig, -1, fs, out, 0, 4000) == StandaloneOpus.ERROR_BAD_ARG, "neg offset");
        check(e.encode(sig, sig.length - 10, fs, out, 0, 4000) == StandaloneOpus.ERROR_BAD_ARG, "pcm too short");
        check(e.encode(sig, 0, fs, out, 1, 4000) == StandaloneOpus.ERROR_BAD_ARG, "out too short");
        check(e.encode(sig, 0, 0, out, 0, 4000) == StandaloneOpus.ERROR_BAD_ARG, "zero frame");
        check(e.encode(sig, 0, Integer.MAX_VALUE, out, 0, 4000) == StandaloneOpus.ERROR_BAD_ARG, "huge frame");
        check(e.encode(sig, Integer.MAX_VALUE, fs, out, 0, 4000) == StandaloneOpus.ERROR_BAD_ARG, "huge offset");
        check(e.encode(sig, 0, fs, out, 0, 100) <= 100, "small buffer");
        check(e.reset() == 0, "reset");
        e.close();
        e.close();  // idempotent
        check(e.encode(sig, 0, fs, out, 0, 4000) == StandaloneOpus.ERROR_INVALID_STATE, "use after close");
        check(e.setBitrate(1) == StandaloneOpus.ERROR_INVALID_STATE, "set after close");
        check(e.getCtl(StandaloneOpus.CTL_GET_BITRATE, v) == StandaloneOpus.ERROR_INVALID_STATE, "get after close");
      }
    }

    // A packet is not one frame: 60 ms at 300 kbit/s CBR is a packet with several coded frames (2250
    // bytes), longer than 1275. It must encode, decode and be offered; the limit is 61440 on both sides.
    check(StandaloneOpus.MAX_PACKET_BYTES == 61440 && StandaloneOpus.MAX_ENCODE_BYTES == 61440, "limits");
    try (StandaloneOpusEncoder e = phoneEncoder(0); StandaloneOpusDecoder d = StandaloneOpusDecoder.create(48000, 1, 0)) {
      check(e.setBitrate(300000) == 0, "high bitrate");
      byte[] big = new byte[StandaloneOpus.MAX_ENCODE_BYTES];
      short[] pcm = new short[fs];
      int largest = 0;
      for (int i = 0; i < 6; i++) {
        int n = e.encode(sig, i * fs, fs, big, 0, big.length);
        check(n > 0, "big encode " + n);
        largest = Math.max(largest, n);
        check(d.decode(big, 0, n, pcm, 0, fs, false) == fs, "big decode");
        check(d.offerRedundancy(big, 0, n) >= 0, "big offer");
      }
      check(largest > 1275, "packets above 1275 bytes were produced: " + largest);
      check(e.encode(sig, 0, fs, new byte[StandaloneOpus.MAX_ENCODE_BYTES + 1], 0,
                StandaloneOpus.MAX_ENCODE_BYTES + 1) == StandaloneOpus.ERROR_BAD_ARG, "encode over the limit");
      byte[] over = new byte[StandaloneOpus.MAX_PACKET_BYTES + 1];
      check(d.decode(over, 0, over.length, pcm, 0, fs, false) == StandaloneOpus.ERROR_BAD_ARG, "decode over the limit");
      check(d.offerRedundancy(over, 0, over.length) == StandaloneOpus.ERROR_BAD_ARG, "offer over the limit");
      check(d.decode(over, 0, StandaloneOpus.MAX_PACKET_BYTES, pcm, 0, fs, false)
                == StandaloneOpus.ERROR_INVALID_PACKET, "decode at the limit reaches libopus");
      // Reset keeps the settings; the documented decoder controls exist.
      int[] v = new int[1];
      check(d.setComplexity(7) == 0 && d.reset() == 0, "decoder reset");
      check(d.getCtl(StandaloneOpus.CTL_DEC_GET_COMPLEXITY, v) == 0 && v[0] == 7, "complexity kept by reset");
      check(d.setCtl(StandaloneOpus.CTL_DEC_SET_PHASE_INVERSION_DISABLED, 1) == 0, "phase inversion set");
      check(d.getCtl(StandaloneOpus.CTL_DEC_GET_PHASE_INVERSION_DISABLED, v) == 0 && v[0] == 1, "phase inversion get");
      check(d.getCtl(StandaloneOpus.CTL_DEC_GET_PITCH, v) == 0, "pitch get");
      check(d.setCtl(StandaloneOpus.CTL_SET_BITRATE, 1) == StandaloneOpus.ERROR_UNIMPLEMENTED, "encoder control on decoder");
      d.close();
      check(d.recoverableFrames(fs) == 0, "recoverableFrames after close is 0");
      check(d.decodeRecovered(1, fs, pcm, 0) == StandaloneOpus.ERROR_INVALID_STATE, "decodeRecovered after close");
    }

    // Determinism through the JNI copy: two encoders, same bytes.
    try (StandaloneOpusEncoder a = phoneEncoder(100); StandaloneOpusEncoder b = phoneEncoder(100)) {
      byte[] oa = new byte[400], ob = new byte[400];
      for (int i = 0; i < 20; i++) {
        int na = a.encode(sig, i * fs, fs, oa, 0, 400), nb = b.encode(sig, i * fs, fs, ob, 0, 400);
        check(na == nb && Arrays.equals(Arrays.copyOf(oa, na), packets[i].length == na ? packets[i] : null)
            && Arrays.equals(Arrays.copyOf(oa, na), Arrays.copyOf(ob, nb)), "same packets");
      }
    }

    // Decode: plain, with an offset, concealment, FEC flag errors.
    try (StandaloneOpusDecoder d = StandaloneOpusDecoder.create(48000, 1, 0)) {
      short[] pcm = new short[fs + 10];
      Arrays.fill(pcm, (short) 0x5a5a);
      double energy = 0;
      for (int i = 0; i < 40; i++) {
        int n = d.decode(packets[i], 0, packets[i].length, pcm, 5, fs, false);
        check(n == fs, "decode " + n);
        for (int k = 5; k < 5 + n; k++) energy += (double) pcm[k] * pcm[k];
        check(pcm[0] == 0x5a5a && pcm[1] == 0x5a5a && pcm[2] == 0x5a5a && pcm[3] == 0x5a5a
            && pcm[4] == 0x5a5a && pcm[fs + 5] == 0x5a5a && pcm[fs + 9] == 0x5a5a, "guards intact");
      }
      check(energy > 1e6, "decoded audio is not silent");
      int[] v = new int[1];
      check(d.getCtl(StandaloneOpus.CTL_DEC_GET_LAST_PACKET_DURATION, v) == 0 && v[0] == fs, "last duration");
      check(d.setComplexity(5) == 0, "dec complexity");
      check(d.getCtl(StandaloneOpus.CTL_DEC_GET_COMPLEXITY, v) == 0 && v[0] == 5, "dec complexity get");
      check(d.setCtl(StandaloneOpus.CTL_SET_BITRATE, 1) == StandaloneOpus.ERROR_UNIMPLEMENTED, "enc ctl on dec");
      check(d.conceal(pcm, 5, fs) == fs, "conceal");
      check(d.decode(null, 0, 10, pcm, 0, fs, false) == StandaloneOpus.ERROR_BAD_ARG, "null packet");
      check(d.decode(packets[0], 0, 0, pcm, 0, fs, false) == StandaloneOpus.ERROR_BAD_ARG, "empty packet");
      check(d.decode(packets[0], 1, packets[0].length, pcm, 0, fs, false) == StandaloneOpus.ERROR_BAD_ARG, "packet range");
      check(d.decode(packets[0], 0, packets[0].length, pcm, 0, fs + 1000, false) == StandaloneOpus.ERROR_BAD_ARG, "pcm short");
      check(d.conceal(pcm, 0, 0) == StandaloneOpus.ERROR_BAD_ARG, "conceal zero");
      check(d.conceal(pcm, 11, fs) == StandaloneOpus.ERROR_BAD_ARG, "conceal range");
    }

    // Deep redundancy: a gap of 3 packets, the carrier offered, frames recovered oldest first.
    try (StandaloneOpusDecoder d = StandaloneOpusDecoder.create(
             48000, 1, StandaloneOpus.OPTION_REQUIRE_REDUNDANCY)) {
      short[] pcm = new short[fs];
      d.setComplexity(5);
      for (int i = 0; i < 40; i++) d.decode(packets[i], 0, packets[i].length, pcm, 0, fs, false);
      int carrier = 43;
      int reach = d.offerRedundancy(packets[carrier], 0, packets[carrier].length);
      check(reach > 3 * fs, "reach " + reach);
      int frames3 = d.recoverableFrames(fs);
      check(frames3 >= 3 && frames3 <= StandaloneOpus.MAX_RECOVERED_FRAMES, "recoverable " + frames3);
      double energy = 0;
      for (int k = 3; k >= 1; k--) {
        int n = d.decodeRecovered(k, fs, pcm, 0);
        check(n == fs, "recovered " + n);
        for (int i = 0; i < n; i++) energy += (double) pcm[i] * pcm[i];
      }
      check(energy > 1e6, "recovered audio is not silent");
      check(d.decodeRecovered(0, fs, pcm, 0) == StandaloneOpus.ERROR_BAD_ARG, "distance 0");
      check(d.decodeRecovered(frames3 + 1, fs, pcm, 0) == StandaloneOpus.ERROR_BAD_ARG, "distance over reach");
      check(d.decodeRecovered(1, fs, pcm, 1) == StandaloneOpus.ERROR_BAD_ARG, "pcm range");
      check(d.decode(packets[carrier], 0, packets[carrier].length, pcm, 0, fs, false) == fs, "carrier decodes");
      d.clearRedundancy();
      check(d.recoverableFrames(fs) == 0, "cleared");
      check(d.offerRedundancy(null, 0, 10) == StandaloneOpus.ERROR_BAD_ARG, "offer null");
      check(d.offerRedundancy(packets[0], 0, 0) == StandaloneOpus.ERROR_BAD_ARG, "offer empty");
      check(d.offerRedundancy(packets[0], 5, 1000) == StandaloneOpus.ERROR_BAD_ARG, "offer range");
    }

    // Hostile input through the JNI copy.
    Random rnd = new Random(7);
    try (StandaloneOpusDecoder d = StandaloneOpusDecoder.create(48000, 1, 0)) {
      short[] pcm = new short[fs];
      byte[] junk = new byte[1400];
      for (int it = 0; it < 3000; it++) {
        int len = 1 + rnd.nextInt(1300);
        rnd.nextBytes(junk);
        d.decode(junk, 0, len, pcm, 0, fs, rnd.nextBoolean());
        d.offerRedundancy(junk, 0, len);
        d.decodeRecovered(1 + rnd.nextInt(20), fs, pcm, 0);
      }
      byte[] real = packets[35];
      for (int cut = 1; cut <= real.length; cut++) {
        d.offerRedundancy(real, 0, cut);
        int fr = d.recoverableFrames(fs);
        if (fr > 0) d.decodeRecovered(1 + rnd.nextInt(fr), fs, pcm, 0);
        d.decode(real, 0, cut, pcm, 0, fs, false);
      }
    }

    // Many objects at once, create/destroy loops, use across two threads.
    StandaloneOpusEncoder[] es = new StandaloneOpusEncoder[40];
    StandaloneOpusDecoder[] ds = new StandaloneOpusDecoder[40];
    for (int i = 0; i < 40; i++) {
      es[i] = phoneEncoder(0);
      ds[i] = StandaloneOpusDecoder.create(48000, 1, 0);
    }
    byte[] ob = new byte[400];
    short[] pp = new short[fs];
    for (int f = 0; f < 6; f++) {
      for (int i = 0; i < 40; i++) {
        int n = es[i].encode(sig, f * fs, fs, ob, 0, 400);
        check(n == 240 && ds[i].decode(ob, 0, n, pp, 0, fs, false) == fs, "many");
      }
    }
    for (int i = 0; i < 40; i++) {
      es[i].close();
      ds[i].close();
    }
    for (int i = 0; i < 2000; i++) {
      try (StandaloneOpusEncoder e = StandaloneOpusEncoder.create(16000, 1, StandaloneOpus.APPLICATION_AUDIO, 0);
           StandaloneOpusDecoder d = StandaloneOpusDecoder.create(16000, 2, 0)) {
        check(e.channels() == 1 && d.channels() == 2, "props");
      }
    }
    final boolean[] bad2 = new boolean[1];
    Thread t1 = new Thread(() -> {
      try (StandaloneOpusEncoder e = phoneEncoder(0)) {
        byte[] o = new byte[400];
        for (int i = 0; i < 60; i++) if (e.encode(sig, i * fs, fs, o, 0, 400) != 240) bad2[0] = true;
      }
    });
    Thread t2 = new Thread(() -> {
      try (StandaloneOpusDecoder d = StandaloneOpusDecoder.create(48000, 1, 0)) {
        short[] p = new short[fs];
        for (int i = 0; i < 60; i++) if (d.decode(packets[i], 0, packets[i].length, p, 0, fs, false) != fs) bad2[0] = true;
      }
    });
    t1.start(); t2.start(); t1.join(); t2.join();
    check(!bad2[0], "two threads");

    // close() while another thread is inside a call: serialised, no crash.
    final StandaloneOpusEncoder shared = phoneEncoder(0);
    Thread user = new Thread(() -> {
      byte[] o = new byte[400];
      for (int i = 0; i < 80; i++) {
        int n = shared.encode(sig, (i % frames) * fs, fs, o, 0, 400);
        if (n != 240 && n != StandaloneOpus.ERROR_INVALID_STATE) bad2[0] = true;
      }
    });
    user.start();
    Thread.sleep(5);
    shared.close();
    user.join();
    check(!bad2[0], "close during use");

    // Control sweep: every request number -300..20000 and the int32 extremes, both directions, encoder and
    // decoder. A number not on the list for that direction is ERROR_UNIMPLEMENTED; the listed ones reach libopus.
    {
      final int[] encSet = {4000, 4002, 4004, 4006, 4008, 4010, 4012, 4014, 4016, 4020, 4022, 4024, 4036, 4040, 4042, 4046, 4050};
      final int[] encGet = {4001, 4003, 4005, 4007, 4009, 4011, 4013, 4015, 4017, 4021, 4023, 4025, 4037, 4041, 4043, 4047, 4051};
      final int[] decSet = {4010, 4034, 4046};
      final int[] decGet = {4009, 4011, 4029, 4033, 4039, 4045, 4047};
      final int[] vals = {0, 1, -1, 2, 5006, 101, Integer.MAX_VALUE, Integer.MIN_VALUE, 123456789};
      int[] reqs = new int[20301 + 6];
      for (int i = 0; i < 20301; i++) reqs[i] = -300 + i;
      reqs[20301] = Integer.MIN_VALUE; reqs[20302] = Integer.MAX_VALUE; reqs[20303] = Integer.MAX_VALUE - 1;
      reqs[20304] = 4002 + 65536; reqs[20305] = 4002 - 65536;
      long wrong = 0, calls = 0;
      try (StandaloneOpusEncoder e = phoneEncoder(0); StandaloneOpusDecoder d = StandaloneOpusDecoder.create(48000, 1, 0)) {
        int[] o = new int[1];
        for (int r : reqs) {
          boolean encS = contains(encSet, r), encG = contains(encGet, r), decS = contains(decSet, r), decG = contains(decGet, r);
          for (int v : vals) {
            int a = e.setCtl(r, v), b = e.getCtl(r, o), c = d.setCtl(r, v), f = d.getCtl(r, o);
            calls += 4;
            if (encS == (a == StandaloneOpus.ERROR_UNIMPLEMENTED)) wrong++;
            if (encG == (b == StandaloneOpus.ERROR_UNIMPLEMENTED)) wrong++;
            if (decS == (c == StandaloneOpus.ERROR_UNIMPLEMENTED)) wrong++;
            if (decG == (f == StandaloneOpus.ERROR_UNIMPLEMENTED)) wrong++;
          }
        }
      }
      check(wrong == 0, "control sweep: " + wrong + " unexpected in " + calls + " calls");
      System.out.println("ctl sweep: " + calls + " calls");
      try (StandaloneOpusEncoder e = phoneEncoder(0); StandaloneOpusDecoder d = StandaloneOpusDecoder.create(48000, 1, 0)) {
        check(e.setCtl(StandaloneOpus.CTL_SET_COMPLEXITY, 10) == 0 && e.setCtl(StandaloneOpus.CTL_SET_COMPLEXITY, 11) < 0
            && e.setCtl(StandaloneOpus.CTL_SET_COMPLEXITY, -1) < 0, "encoder complexity edges");
        check(e.setCtl(StandaloneOpus.CTL_SET_PACKET_LOSS_PERC, 100) == 0 && e.setCtl(StandaloneOpus.CTL_SET_PACKET_LOSS_PERC, 101) < 0,
            "encoder loss edges");
        check(d.setCtl(StandaloneOpus.CTL_DEC_SET_COMPLEXITY, 10) == 0 && d.setCtl(StandaloneOpus.CTL_DEC_SET_COMPLEXITY, 11) < 0,
            "decoder complexity edges");
      }
    }

    System.out.println("jni check: " + checks + " checks, " + failed + " failed");
    System.exit(failed == 0 ? 0 : 1);
  }

  static boolean contains(int[] a, int r) {
    for (int x : a) if (x == r) return true;
    return false;
  }
}
