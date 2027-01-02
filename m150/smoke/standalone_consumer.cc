// Out-of-tree consumer smoke test for the stand-alone Opus codec of the M150
// Windows library.
//
// Compiled and linked by m150/ci/link-smoke.py using ONLY the release files
// (webrtc-headers.zip, build-flags.json, webrtc.lib, libcxx.lib). It proves
// that a program that includes the shipped header and links the shipped
// library can use the codec, and that the library under it is the one the
// phones carry:
//   1. the build facts: libopus 1.6.1, deep concealment and deep redundancy
//      compiled in, and the CPU kernel picked at run time (avx2 when the CPU
//      reports AVX2 and FMA, never the plain C kernel when it reports AVX2);
//   2. an encoder and a decoder in the phone profile (48 kHz mono, 60 ms,
//      32 kbit/s CBR, redundancy 1000 ms): every packet is 240 bytes, a
//      lossless round trip returns 2880 samples per frame with audio in them;
//   3. three lost frames are recovered from the redundancy of the next packet,
//      oldest first, and are closer to what a lossless decode gives than
//      concealment is;
//   4. bad arguments and hostile packets return codes (no crash);
//   5. the engine's own C++ settings (its tuning header, the redundancy setter,
//      the stats line) are reachable from the shipped headers and independent
//      of the stand-alone objects.
//
// Output carries verdicts only.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <intrin.h>
#endif

#include "modules/audio_coding/codecs/opus/opus_standalone.h"
#include "rtc_base/qaudion_tuning.h"

namespace {

int g_failures = 0;

void Check(bool ok, const char* what) {
  std::printf("[smoke] %-62s %s\n", what, ok ? "ok" : "FAILED");
  if (!ok) ++g_failures;
}

constexpr int kRate = 48000;
constexpr int kFrame = 2880;  // 60 ms
constexpr int kFrames = 64;

// Libopus control numbers (public opus_defines.h values).
constexpr int kSetBitrate = 4002;
constexpr int kSetVbr = 4006;
constexpr int kSetComplexity = 4010;
constexpr int kSetInbandFec = 4012;
constexpr int kSetPacketLoss = 4014;
constexpr int kSetVbrConstraint = 4020;
constexpr int kSetSignal = 4024;
constexpr int kSetExpertFrameDuration = 4040;
constexpr int kSetDredDuration = 4050;
constexpr int kGetDredDuration = 4051;
constexpr int kSignalVoice = 3001;
constexpr int kFrameDuration60 = 5006;
constexpr int kApplicationVoip = 2048;
constexpr int kBadArg = -1;
constexpr int kUnimplemented = -5;

std::vector<int16_t> Signal(int frames) {
  // A voiced-like signal: a slowly moving pitch, a syllable-rate envelope and a little noise.
  std::vector<int16_t> s(static_cast<size_t>(frames) * kFrame);
  double ph = 0;
  uint32_t r = 21;
  for (size_t i = 0; i < s.size(); ++i) {
    const double t = static_cast<double>(i) / kRate;
    const double f0 = 120 + 40 * std::sin(2 * 3.14159265358979 * 0.7 * t + 21);
    ph += 2 * 3.14159265358979 * f0 / kRate;
    const double env = 0.5 + 0.5 * std::sin(2 * 3.14159265358979 * 3.1 * t);
    double v = 0;
    for (int h = 1; h <= 12; ++h) v += std::sin(h * ph) / h;
    r = r * 1664525u + 1013904223u;
    s[i] = static_cast<int16_t>(v * env * 5000 + static_cast<int>((r >> 16) % 400) - 200);
  }
  return s;
}

bool ConfigurePhoneEncoder(webrtc::OpusStandalone& e, int dred_units) {
  bool ok = true;
  ok &= e.EncoderSet(kSetBitrate, 32000) == 0;
  ok &= e.EncoderSet(kSetVbr, 0) == 0;
  ok &= e.EncoderSet(kSetVbrConstraint, 0) == 0;
  ok &= e.EncoderSet(kSetComplexity, 10) == 0;
  ok &= e.EncoderSet(kSetSignal, kSignalVoice) == 0;
  ok &= e.EncoderSet(kSetExpertFrameDuration, kFrameDuration60) == 0;
  ok &= e.EncoderSet(kSetInbandFec, 0) == 0;
  ok &= e.EncoderSet(kSetPacketLoss, 10) == 0;
  if (dred_units > 0) ok &= e.EncoderSet(kSetDredDuration, dred_units) == 0;
  return ok;
}

double Energy(const int16_t* p, int n) {
  double e = 0;
  for (int i = 0; i < n; ++i) e += static_cast<double>(p[i]) * p[i];
  return e;
}

double Distance(const int16_t* a, const int16_t* b, int n) {
  double e = 0;
  for (int i = 0; i < n; ++i) {
    double d = static_cast<double>(a[i]) - b[i];
    e += d * d;
  }
  return e;
}

// What the CPU reports, for the kernel check.
struct Cpu {
  bool avx2 = false;  // AVX2 usable by the OS, and FMA
  bool any_simd = false;
};

Cpu QueryCpu() {
  Cpu c;
#if defined(_WIN32)
  int r[4] = {0, 0, 0, 0};
  __cpuid(r, 0);
  const int max_leaf = r[0];
  __cpuid(r, 1);
  const bool sse41 = (r[2] & (1 << 19)) != 0;
  const bool fma = (r[2] & (1 << 12)) != 0;
  bool avx2_bit = false;
  if (max_leaf >= 7) {
    int s[4] = {0, 0, 0, 0};
    __cpuidex(s, 7, 0);
    avx2_bit = (s[1] & (1 << 5)) != 0;
  }
  // PF_AVX2_INSTRUCTIONS_AVAILABLE = 40: the CPU has it and the OS saves the
  // register state.
  const bool os_avx2 = IsProcessorFeaturePresent(40) != 0;
  c.avx2 = avx2_bit && fma && os_avx2;
  c.any_simd = sse41;
#endif
  return c;
}

}  // namespace

int main() {
  using webrtc::OpusStandalone;

  // --- 1. Build facts --------------------------------------------------------
  const webrtc::OpusStandaloneInfo info = webrtc::OpusStandaloneBuildInfo();
  std::printf("[smoke] build info: %s\n", info.Line().c_str());
  Check(info.library == "libopus 1.6.1", "library is libopus 1.6.1");
  Check(info.deep_plc, "deep packet loss concealment compiled in");
  Check(info.redundancy, "deep redundancy compiled in");
  const Cpu cpu = QueryCpu();
  std::printf("[smoke] cpu: avx2+fma+os=%d sse4.1=%d, kernel picked: %s (arch %d)\n",
              cpu.avx2 ? 1 : 0, cpu.any_simd ? 1 : 0, info.kernel.c_str(), info.arch);
  Check(info.kernel != "c" && info.kernel != "unknown" && info.arch > 0,
        "the run-time kernel is not the plain C one");
  if (cpu.avx2) {
    Check(info.kernel == "avx2", "the CPU reports AVX2: the kernel is avx2");
  }

  // --- 2. Phone profile round trip -------------------------------------------
  int err = 0;
  auto enc = OpusStandalone::Create(kRate, 1, kApplicationVoip, true, false,
                                    webrtc::kOpusStandaloneRequireRedundancy, &err);
  Check(enc != nullptr && err == 0, "encoder created (redundancy required)");
  auto dec = OpusStandalone::Create(kRate, 1, kApplicationVoip, false, true, 0, &err);
  Check(dec != nullptr && err == 0, "decoder created");
  auto ref = OpusStandalone::Create(kRate, 1, kApplicationVoip, false, true, 0, &err);
  auto conc = OpusStandalone::Create(kRate, 1, kApplicationVoip, false, true, 0, &err);
  auto rec = OpusStandalone::Create(kRate, 1, kApplicationVoip, false, true, 0, &err);
  if (!enc || !dec || !ref || !conc || !rec) {
    std::printf("[smoke] FAILED (stopping at a required step)\n");
    return 1;
  }
  Check(ConfigurePhoneEncoder(*enc, 100), "encoder set to the phone profile, redundancy 1000 ms");
  int32_t v = -1;
  Check(enc->EncoderGet(kGetDredDuration, &v) == 0 && v == 100, "redundancy duration reads back");
  Check(dec->DecoderSet(kSetComplexity, 5) == 0 && rec->DecoderSet(kSetComplexity, 5) == 0 &&
            conc->DecoderSet(kSetComplexity, 5) == 0 && ref->DecoderSet(kSetComplexity, 5) == 0,
        "decoders at complexity 5 (deep concealment)");

  const std::vector<int16_t> sig = Signal(kFrames);
  std::vector<std::vector<uint8_t>> pk(kFrames);
  bool sizes = true;
  for (int i = 0; i < kFrames; ++i) {
    std::vector<uint8_t> out(webrtc::kOpusStandaloneMaxEncodeBytes);
    const int n = enc->Encode(&sig[static_cast<size_t>(i) * kFrame], kFrame, out.data(),
                              static_cast<int>(out.size()));
    if (n != 240) sizes = false;
    out.resize(n > 0 ? n : 0);
    pk[i] = out;
  }
  Check(sizes, "every 60 ms packet is 240 bytes");

  std::vector<int16_t> pcm(kFrame);
  std::vector<std::vector<int16_t>> lossless(kFrames, std::vector<int16_t>(kFrame));
  bool decoded = true;
  double energy = 0;
  for (int i = 0; i < kFrames; ++i) {
    const int n = ref->Decode(pk[i].data(), static_cast<int>(pk[i].size()), lossless[i].data(), kFrame, false);
    if (n != kFrame) decoded = false;
    if (i >= 4) energy += Energy(lossless[i].data(), kFrame);
  }
  Check(decoded, "lossless round trip: 2880 samples per frame");
  Check(energy > 1e9, "the decoded audio is not silent");

  // --- 3. Loss recovery ------------------------------------------------------
  const int lost_first = 40, lost_count = 3, carrier = lost_first + lost_count;
  bool ok = true;
  for (int i = 0; i < lost_first; ++i) {
    ok &= rec->Decode(pk[i].data(), static_cast<int>(pk[i].size()), pcm.data(), kFrame, false) == kFrame;
    ok &= conc->Decode(pk[i].data(), static_cast<int>(pk[i].size()), pcm.data(), kFrame, false) == kFrame;
  }
  Check(ok, "decoders in step up to the gap");
  const int reach = rec->OfferRedundancy(pk[carrier].data(), static_cast<int>(pk[carrier].size()));
  std::printf("[smoke] redundancy reach of the carrier packet: %d samples\n", reach);
  Check(reach >= lost_count * kFrame, "the carrier reaches back over the three lost frames");
  const int frames = rec->RecoverableFrames(kFrame);
  Check(frames >= lost_count && frames <= webrtc::kOpusStandaloneMaxRecoveredFrames,
        "recoverable frame count is within bounds");
  double err_rec = 0, err_conc = 0, e_orig = 0;
  bool rec_ok = true;
  for (int k = lost_count; k >= 1; --k) {  // oldest first
    const int idx = carrier - k;
    std::vector<int16_t> a(kFrame), b(kFrame);
    if (rec->DecodeRecovered(k, kFrame, a.data()) != kFrame) rec_ok = false;
    if (conc->Decode(nullptr, 0, b.data(), kFrame, false) != kFrame) rec_ok = false;
    // The decoder output lags the input by a fixed codec delay: best of a few lags.
    double best_rec = 1e30, best_conc = 1e30;
    for (int lag = 0; lag <= 720; lag += 24) {
      const int16_t* orig = &sig[static_cast<size_t>(idx) * kFrame - lag];
      best_rec = std::min(best_rec, Distance(a.data(), orig, kFrame));
      best_conc = std::min(best_conc, Distance(b.data(), orig, kFrame));
    }
    err_rec += best_rec;
    err_conc += best_conc;
    e_orig += Energy(&sig[static_cast<size_t>(idx) * kFrame], kFrame);
  }
  Check(rec_ok, "three frames recovered, three concealed");
  std::printf("[smoke] error against the original (share of its energy): recovered %.3f, concealed %.3f\n", err_rec / e_orig, err_conc / e_orig);
  Check(err_rec < err_conc, "recovered frames are closer than concealment");
  Check(rec->DecodeRecovered(0, kFrame, pcm.data()) == kBadArg, "distance 0 is refused");
  Check(rec->DecodeRecovered(webrtc::kOpusStandaloneMaxRecoveredFrames + 1, kFrame, pcm.data()) == kBadArg,
        "distance over the limit is refused");
  Check(rec->Decode(pk[carrier].data(), static_cast<int>(pk[carrier].size()), pcm.data(), kFrame, false) == kFrame,
        "the carrier packet decodes after the recovered frames");
  rec->ClearRedundancy();
  Check(rec->RecoverableFrames(kFrame) == 0, "the offer is cleared");

  // --- 4. Bad arguments and hostile packets ----------------------------------
  int e2 = 0;
  Check(OpusStandalone::Create(44100, 1, kApplicationVoip, true, true, 0, &e2) == nullptr && e2 == kBadArg,
        "an unsupported rate is refused with a code");
  Check(OpusStandalone::Create(kRate, 3, kApplicationVoip, true, true, 0, &e2) == nullptr && e2 == kBadArg,
        "an unsupported channel count is refused with a code");
  Check(enc->EncoderSet(4028, 0) == kUnimplemented, "a control outside the whitelist is refused");
  std::vector<uint8_t> scratch(4000);
  Check(enc->Encode(nullptr, kFrame, scratch.data(), 4000) < 0,
        "a null input is refused");
  {
    std::vector<uint8_t> junk(1400);
    uint32_t r = 7;
    const bool survived = true;  // reaching this line is the check: no crash, no sanitizer report
    for (int it = 0; it < 2000; ++it) {
      for (auto& b : junk) {
        r = r * 1664525u + 1013904223u;
        b = static_cast<uint8_t>(r >> 24);
      }
      const int len = 1 + static_cast<int>((r >> 8) % 1300);
      dec->Decode(junk.data(), len, pcm.data(), kFrame, (it & 1) != 0);
      dec->OfferRedundancy(junk.data(), len);
      dec->DecodeRecovered(1 + it % 20, kFrame, pcm.data());
    }
    Check(survived, "2000 random packets through decode, offer and recover");
  }

  // --- 5. The engine's own C++ settings are reachable and independent --------
  namespace q = webrtc::qaudion;
  const auto tx_before = q::OpusDredTx();
  q::SetOpusDredDuration(100);
  Check(q::OpusDredDuration() == 100, "engine redundancy setter reads back");
  // A second stand-alone encoder without redundancy makes the packets it made
  // before the engine setter was touched, and the engine counters do not move.
  auto plain_a = OpusStandalone::Create(kRate, 1, kApplicationVoip, true, false, 0, &err);
  auto plain_b = OpusStandalone::Create(kRate, 1, kApplicationVoip, true, false, 0, &err);
  bool same = plain_a && plain_b && ConfigurePhoneEncoder(*plain_a, 0) && ConfigurePhoneEncoder(*plain_b, 0);
  if (same) {
    std::vector<uint8_t> oa(400), ob(400);
    for (int i = 0; i < 8; ++i) {
      const int na = plain_a->Encode(&sig[static_cast<size_t>(i) * kFrame], kFrame, oa.data(), 400);
      q::SetOpusDredDuration(i % 2 ? 100 : 0);  // flipped between the two encodes
      const int nb = plain_b->Encode(&sig[static_cast<size_t>(i) * kFrame], kFrame, ob.data(), 400);
      if (na != nb || std::memcmp(oa.data(), ob.data(), static_cast<size_t>(na)) != 0) same = false;
    }
  }
  Check(same, "the engine setter does not change stand-alone output");
  const auto tx_after = q::OpusDredTx();
  Check(tx_after.packets == tx_before.packets && tx_after.redundancy_bytes == tx_before.redundancy_bytes,
        "stand-alone use does not move the engine counters");
  const std::string stats = q::OpusDredStats();
  std::printf("[smoke] engine redundancy stats: %s\n", stats.c_str());
  Check(stats.find("tx_units=") != std::string::npos && stats.find("rx_enabled=") != std::string::npos,
        "engine redundancy stats line is reachable");
  q::SetOpusDredReceive(false);
  Check(!q::OpusDredReceive(), "engine receive switch reads back");
  q::SetOpusDredReceive(true);
  q::SetOpusDredDuration(0);
  Check(q::OpusDredDuration() == 0, "engine redundancy setter cleared");

  if (g_failures != 0) {
    std::printf("[smoke] FAILED (%d check(s))\n", g_failures);
    return 1;
  }
  std::printf("[smoke] SMOKE-OK\n");
  return 0;
}
