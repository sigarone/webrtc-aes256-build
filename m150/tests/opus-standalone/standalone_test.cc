// Host tests of the stand-alone Opus codec (P27), run under ASAN and UBSAN
// without a WebRTC checkout. The code under test is taken from the patch. The
// engine's own call path (opus_interface.cc, and the tuning in
// qaudion_tuning.cc, both from the patches of the series) is compiled in too,
// so that the independence of the two can be tested for real.
//
// Reference: plain libopus called directly in this file.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "modules/audio_coding/codecs/opus/opus_interface.h"
#include "modules/audio_coding/codecs/opus/opus_standalone.h"
#include "rtc_base/qaudion_tuning.h"
#include "third_party/opus/src/include/opus.h"

using webrtc::OpusStandalone;

// Counts the neural passes (linker --wrap).
static std::atomic<int> g_process_calls{0};
extern "C" int __real_opus_dred_process(OpusDREDDecoder*, const OpusDRED*, OpusDRED*);
extern "C" int __wrap_opus_dred_process(OpusDREDDecoder* d, const OpusDRED* s, OpusDRED* t) {
  g_process_calls++;
  return __real_opus_dred_process(d, s, t);
}

static int g_checks = 0, g_failed = 0;
#define CHECK(cond)                                                \
  do {                                                             \
    ++g_checks;                                                    \
    if (!(cond)) {                                                 \
      ++g_failed;                                                  \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
    }                                                              \
  } while (0)

namespace {

struct Rng {
  uint64_t s;
  explicit Rng(uint64_t seed) : s(seed * 2862933555777941757ULL + 3037000493ULL) {}
  uint32_t Next() {
    s = s * 6364136223846793005ULL + 1442695040888963407ULL;
    return static_cast<uint32_t>(s >> 33);
  }
  int Range(int n) { return static_cast<int>(Next() % static_cast<uint32_t>(n)); }
};

// Voiced-speech-like signal: varying pitch, harmonics, syllable envelope, a little noise.
std::vector<int16_t> Signal(int rate, int channels, int samples_per_ch, int seed) {
  Rng rng(seed);
  std::vector<int16_t> out(static_cast<size_t>(samples_per_ch) * channels);
  double phase = 0;
  for (int i = 0; i < samples_per_ch; ++i) {
    double t = static_cast<double>(i) / rate;
    double f0 = 120 + 40 * std::sin(2 * M_PI * 0.7 * t + seed);
    phase += 2 * M_PI * f0 / rate;
    double env = 0.5 + 0.5 * std::sin(2 * M_PI * 3.1 * t);
    double v = 0;
    for (int h = 1; h <= 12; ++h) v += std::sin(h * phase) / h;
    v = v * env * 5000 + (static_cast<int>(rng.Next() % 400) - 200);
    for (int c = 0; c < channels; ++c)
      out[static_cast<size_t>(i) * channels + c] = static_cast<int16_t>(v * (c ? 0.8 : 1.0));
  }
  return out;
}

double Energy(const int16_t* p, int n) {
  double e = 0;
  for (int i = 0; i < n; ++i) e += static_cast<double>(p[i]) * p[i];
  return e;
}

double ErrEnergy(const int16_t* a, const int16_t* b, int n) {
  double e = 0;
  for (int i = 0; i < n; ++i) {
    double d = static_cast<double>(a[i]) - b[i];
    e += d * d;
  }
  return e;
}

// The phone-style profile: 48 kHz mono, 60 ms, CBR 32 kbit/s.
struct Profile {
  int rate = 48000, channels = 1, app = OPUS_APPLICATION_VOIP, bitrate = 32000;
  int frame_ms = 60, complexity = 10, fec = 0, loss = 10, dred = 0;
  bool cbr = true;
};

int FrameSamples(const Profile& p) { return p.rate / 1000 * p.frame_ms; }

int ExpertDuration(int ms) {
  switch (ms) {
    case 20: return OPUS_FRAMESIZE_20_MS;
    case 40: return OPUS_FRAMESIZE_40_MS;
    case 60: return OPUS_FRAMESIZE_60_MS;
    default: return OPUS_FRAMESIZE_ARG;
  }
}

void Configure(OpusStandalone* e, const Profile& p) {
  CHECK(e->EncoderSet(OPUS_SET_BITRATE_REQUEST, p.bitrate) == OPUS_OK);
  CHECK(e->EncoderSet(OPUS_SET_VBR_REQUEST, p.cbr ? 0 : 1) == OPUS_OK);
  CHECK(e->EncoderSet(OPUS_SET_VBR_CONSTRAINT_REQUEST, 0) == OPUS_OK);
  CHECK(e->EncoderSet(OPUS_SET_COMPLEXITY_REQUEST, p.complexity) == OPUS_OK);
  CHECK(e->EncoderSet(OPUS_SET_SIGNAL_REQUEST, OPUS_SIGNAL_VOICE) == OPUS_OK);
  CHECK(e->EncoderSet(OPUS_SET_MAX_BANDWIDTH_REQUEST, OPUS_BANDWIDTH_FULLBAND) == OPUS_OK);
  CHECK(e->EncoderSet(OPUS_SET_DTX_REQUEST, 0) == OPUS_OK);
  CHECK(e->EncoderSet(OPUS_SET_INBAND_FEC_REQUEST, p.fec) == OPUS_OK);
  CHECK(e->EncoderSet(OPUS_SET_PACKET_LOSS_PERC_REQUEST, p.loss) == OPUS_OK);
  CHECK(e->EncoderSet(OPUS_SET_LSB_DEPTH_REQUEST, 16) == OPUS_OK);
  CHECK(e->EncoderSet(OPUS_SET_EXPERT_FRAME_DURATION_REQUEST, ExpertDuration(p.frame_ms)) ==
        OPUS_OK);
  if (p.dred > 0) CHECK(e->EncoderSet(OPUS_SET_DRED_DURATION_REQUEST, p.dred) == OPUS_OK);
}

// The same settings straight on libopus (the reference).
OpusEncoder* RefEncoder(const Profile& p) {
  int err = 0;
  OpusEncoder* e = opus_encoder_create(p.rate, p.channels, p.app, &err);
  CHECK(err == OPUS_OK && e);
  opus_encoder_ctl(e, OPUS_SET_BITRATE(p.bitrate));
  opus_encoder_ctl(e, OPUS_SET_VBR(p.cbr ? 0 : 1));
  opus_encoder_ctl(e, OPUS_SET_VBR_CONSTRAINT(0));
  opus_encoder_ctl(e, OPUS_SET_COMPLEXITY(p.complexity));
  opus_encoder_ctl(e, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
  opus_encoder_ctl(e, OPUS_SET_MAX_BANDWIDTH(OPUS_BANDWIDTH_FULLBAND));
  opus_encoder_ctl(e, OPUS_SET_DTX(0));
  opus_encoder_ctl(e, OPUS_SET_INBAND_FEC(p.fec));
  opus_encoder_ctl(e, OPUS_SET_PACKET_LOSS_PERC(p.loss));
  opus_encoder_ctl(e, OPUS_SET_LSB_DEPTH(16));
  opus_encoder_ctl(e, OPUS_SET_EXPERT_FRAME_DURATION(ExpertDuration(p.frame_ms)));
  if (p.dred > 0) opus_encoder_ctl(e, OPUS_SET_DRED_DURATION(p.dred));
  return e;
}

std::unique_ptr<OpusStandalone> MakeEncoder(const Profile& p, int options = 0) {
  int err = 0;
  auto c = OpusStandalone::Create(p.rate, p.channels, p.app, true, false, options, &err);
  CHECK(c && err == OPUS_OK);
  if (c) Configure(c.get(), p);
  return c;
}

std::unique_ptr<OpusStandalone> MakeDecoder(const Profile& p, int options = 0) {
  int err = 0;
  auto c = OpusStandalone::Create(p.rate, p.channels, 0, false, true, options, &err);
  CHECK(c && err == OPUS_OK);
  return c;
}

using Packets = std::vector<std::vector<uint8_t>>;

Packets EncodeAll(OpusStandalone* e, const Profile& p, const std::vector<int16_t>& sig,
                  int frames) {
  Packets out;
  const int fs = FrameSamples(p);
  std::vector<uint8_t> buf(4000);
  for (int i = 0; i < frames; ++i) {
    int n = e->Encode(&sig[static_cast<size_t>(i) * fs * p.channels], fs, buf.data(), 4000);
    CHECK(n > 0);
    out.emplace_back(buf.begin(), buf.begin() + (n > 0 ? n : 0));
  }
  return out;
}

Packets EncodeAllRef(OpusEncoder* e, const Profile& p, const std::vector<int16_t>& sig,
                     int frames) {
  Packets out;
  const int fs = FrameSamples(p);
  std::vector<uint8_t> buf(4000);
  for (int i = 0; i < frames; ++i) {
    int n = opus_encode(e, &sig[static_cast<size_t>(i) * fs * p.channels], fs, buf.data(), 4000);
    CHECK(n > 0);
    out.emplace_back(buf.begin(), buf.begin() + (n > 0 ? n : 0));
  }
  return out;
}

int DecodeP(OpusStandalone* d, const std::vector<uint8_t>& pk, int16_t* pcm, int fs, bool fec) {
  return d->Decode(pk.data(), static_cast<int>(pk.size()), pcm, fs, fec);
}

// ---------------------------------------------------------------- tests

void TestCreateErrors() {
  int err = 0;
  CHECK(!OpusStandalone::Create(44100, 1, OPUS_APPLICATION_VOIP, true, true, 0, &err) &&
        err == OPUS_BAD_ARG);
  CHECK(!OpusStandalone::Create(48000, 3, OPUS_APPLICATION_VOIP, true, true, 0, &err) &&
        err == OPUS_BAD_ARG);
  CHECK(!OpusStandalone::Create(48000, 0, OPUS_APPLICATION_VOIP, true, true, 0, &err) &&
        err == OPUS_BAD_ARG);
  CHECK(!OpusStandalone::Create(48000, 1, 1234, true, false, 0, &err) && err == OPUS_BAD_ARG);
  CHECK(!OpusStandalone::Create(48000, 1, OPUS_APPLICATION_VOIP, false, false, 0, &err) &&
        err == OPUS_BAD_ARG);
  CHECK(!OpusStandalone::Create(-1, 1, OPUS_APPLICATION_VOIP, true, true, 0, &err) &&
        err == OPUS_BAD_ARG);
  auto ok = OpusStandalone::Create(16000, 1, OPUS_APPLICATION_VOIP, true, true, 0, nullptr);
  CHECK(ok != nullptr);
  // Loud failure: redundancy required but not built in gives no object, never a pass-through.
  const bool dred = webrtc::OpusStandaloneBuildInfo().redundancy;
  auto req = OpusStandalone::Create(48000, 1, OPUS_APPLICATION_VOIP, true, true,
                                    webrtc::kOpusStandaloneRequireRedundancy, &err);
  if (dred) {
    CHECK(req != nullptr);
  } else {
    CHECK(!req && err == OPUS_UNIMPLEMENTED);
  }
  auto enc_only = OpusStandalone::Create(48000, 1, OPUS_APPLICATION_VOIP, true, false, 0, &err);
  CHECK(enc_only && !enc_only->has_decoder());
  int16_t pcm[2880] = {0};
  uint8_t pk[10] = {1};
  CHECK(enc_only->Decode(pk, 10, pcm, 2880, false) == OPUS_INVALID_STATE);
  CHECK(enc_only->OfferRedundancy(pk, 10) == OPUS_INVALID_STATE);
  CHECK(enc_only->DecoderSet(OPUS_SET_COMPLEXITY_REQUEST, 5) == OPUS_INVALID_STATE);
  auto dec_only = OpusStandalone::Create(48000, 1, 0, false, true, 0, &err);
  CHECK(dec_only && !dec_only->has_encoder());
  uint8_t out[100];
  CHECK(dec_only->Encode(pcm, 960, out, 100) == OPUS_INVALID_STATE);
  CHECK(dec_only->EncoderSet(OPUS_SET_BITRATE_REQUEST, 32000) == OPUS_INVALID_STATE);
}

void TestBuildInfo() {
  auto info = webrtc::OpusStandaloneBuildInfo();
  CHECK(info.library.rfind("libopus", 0) == 0);
  CHECK(info.redundancy == (opus_dred_get_size() > 0));
  const std::string line = info.Line();
  CHECK(line.find("lib=libopus") == 0);
  CHECK(line.find(" redundancy=") != std::string::npos);
  CHECK(line.find(" kernel=") != std::string::npos);
  CHECK(std::string(opus_get_version_string()) == info.library);
}

void TestControlWhitelist() {
  Profile p;
  auto e = MakeEncoder(p);
  CHECK(e->EncoderSet(OPUS_RESET_STATE, 0) == OPUS_UNIMPLEMENTED);
  CHECK(e->EncoderSet(4028 /*OPUS_GET_FINAL_RANGE*/, 0) == OPUS_UNIMPLEMENTED);
  CHECK(e->EncoderSet(0x7fffffff, 1) == OPUS_UNIMPLEMENTED);
  CHECK(e->EncoderSet(-5, 1) == OPUS_UNIMPLEMENTED);
  int32_t v = 0;
  CHECK(e->EncoderGet(OPUS_SET_BITRATE_REQUEST, &v) == OPUS_UNIMPLEMENTED);
  CHECK(e->EncoderSet(OPUS_GET_BITRATE_REQUEST, 1) == OPUS_UNIMPLEMENTED);
  CHECK(e->EncoderGet(OPUS_GET_BITRATE_REQUEST, nullptr) == OPUS_BAD_ARG);
  CHECK(e->EncoderGet(OPUS_GET_BITRATE_REQUEST, &v) == OPUS_OK && v == 32000);
  CHECK(e->EncoderGet(OPUS_GET_VBR_REQUEST, &v) == OPUS_OK && v == 0);
  CHECK(e->EncoderGet(OPUS_GET_COMPLEXITY_REQUEST, &v) == OPUS_OK && v == 10);
  CHECK(e->EncoderGet(OPUS_GET_EXPERT_FRAME_DURATION_REQUEST, &v) == OPUS_OK &&
        v == OPUS_FRAMESIZE_60_MS);
  CHECK(e->EncoderGet(OPUS_GET_LSB_DEPTH_REQUEST, &v) == OPUS_OK && v == 16);
  CHECK(e->EncoderSet(OPUS_SET_COMPLEXITY_REQUEST, 11) < 0);
  CHECK(e->EncoderSet(OPUS_SET_PACKET_LOSS_PERC_REQUEST, 101) < 0);
  auto d = MakeDecoder(p);
  CHECK(d->DecoderSet(OPUS_SET_BITRATE_REQUEST, 1) == OPUS_UNIMPLEMENTED);
  CHECK(d->DecoderSet(OPUS_RESET_STATE, 0) == OPUS_UNIMPLEMENTED);
  CHECK(d->DecoderSet(OPUS_SET_COMPLEXITY_REQUEST, 5) == OPUS_OK);
  CHECK(d->DecoderGet(OPUS_GET_COMPLEXITY_REQUEST, &v) == OPUS_OK && v == 5);
  CHECK(d->DecoderGet(OPUS_GET_SAMPLE_RATE_REQUEST, &v) == OPUS_OK && v == 48000);
  CHECK(d->DecoderGet(OPUS_GET_LAST_PACKET_DURATION_REQUEST, &v) == OPUS_OK && v == 0);
  CHECK(d->DecoderSet(OPUS_SET_GAIN_REQUEST, 256) == OPUS_OK);
  CHECK(d->DecoderGet(OPUS_GET_GAIN_REQUEST, &v) == OPUS_OK && v == 256);
}

// 16 and 48 kHz, mono, 20/40/60 ms: packets and decoded audio are bit-identical to plain
// libopus with the same controls, and the audio is the input's.
void TestRoundTrip() {
  for (int rate : {16000, 48000}) {
    for (int ms : {20, 40, 60}) {
      Profile p;
      p.rate = rate;
      p.frame_ms = ms;
      const int frames = 1000 / ms * 2, fs = FrameSamples(p);
      auto sig = Signal(rate, 1, fs * frames, 7);
      auto enc = MakeEncoder(p);
      OpusEncoder* ref = RefEncoder(p);
      Packets a = EncodeAll(enc.get(), p, sig, frames);
      CHECK(a == EncodeAllRef(ref, p, sig, frames));
      opus_encoder_destroy(ref);
      auto dec = MakeDecoder(p);
      int err = 0;
      OpusDecoder* rd = opus_decoder_create(rate, 1, &err);
      std::vector<int16_t> out, buf(fs), rbuf(fs);
      for (size_t i = 0; i < a.size(); ++i) {
        int n = DecodeP(dec.get(), a[i], buf.data(), fs, false);
        int rn = opus_decode(rd, a[i].data(), static_cast<opus_int32>(a[i].size()), rbuf.data(),
                             fs, 0);
        CHECK(n == fs && rn == n);
        CHECK(std::memcmp(buf.data(), rbuf.data(), sizeof(int16_t) * fs) == 0);
        out.insert(out.end(), buf.begin(), buf.begin() + fs);
      }
      opus_decoder_destroy(rd);
      double ei = Energy(&sig[fs], static_cast<int>(sig.size()) - fs);
      double eo = Energy(&out[fs], static_cast<int>(out.size()) - fs);
      CHECK(eo > 0.2 * ei && eo < 3.0 * ei);
      int32_t dur = 0;
      CHECK(dec->DecoderGet(OPUS_GET_LAST_PACKET_DURATION_REQUEST, &dur) == OPUS_OK && dur == fs);
    }
  }
}

void TestStereo() {
  Profile p;
  p.channels = 2;
  p.frame_ms = 20;
  p.bitrate = 64000;
  p.cbr = false;
  auto sig = Signal(48000, 2, FrameSamples(p) * 50, 3);
  auto enc = MakeEncoder(p);
  OpusEncoder* ref = RefEncoder(p);
  CHECK(EncodeAll(enc.get(), p, sig, 50) == EncodeAllRef(ref, p, sig, 50));
  opus_encoder_destroy(ref);
  CHECK(enc->channels() == 2 && enc->sample_rate_hz() == 48000);
}

// The phone profile: 60 ms at 32 kbit/s CBR is exactly 240 bytes: inside the 256-byte block rule
// (2-byte header plus 14 bytes of margin) and the 284-byte limit, also with redundancy on.
void TestCbrSizes() {
  for (int dred : {0, 100}) {
    if (dred && !webrtc::OpusStandaloneBuildInfo().redundancy) continue;
    Profile p;
    p.dred = dred;
    const int frames = 200;
    auto sig = Signal(48000, 1, FrameSamples(p) * frames, 11);
    auto enc = MakeEncoder(p);
    Packets pk = EncodeAll(enc.get(), p, sig, frames);
    size_t mn = 9999, mx = 0;
    for (auto& x : pk) {
      mn = std::min(mn, x.size());
      mx = std::max(mx, x.size());
    }
    std::printf("cbr 32k/60ms dred=%d: packet bytes min %zu max %zu\n", dred, mn, mx);
    CHECK(mn == 240 && mx == 240);
    CHECK(mx + 2 + 14 <= 256);
    CHECK(mx <= 284);
  }
  Profile p;
  auto sig = Signal(48000, 1, FrameSamples(p), 1);
  auto enc = MakeEncoder(p);
  std::vector<uint8_t> guard(300, 0xAB);
  int n = enc->Encode(sig.data(), FrameSamples(p), guard.data(), 100);
  CHECK(n < 0 || n <= 100);
  for (size_t i = 100; i < guard.size(); ++i) CHECK(guard[i] == 0xAB);
}

// In-band FEC and concealment: the same results as plain libopus.
void TestFecAndConceal() {
  for (int ms : {20, 60}) {
    Profile p;
    p.frame_ms = ms;
    p.fec = 1;
    p.loss = 20;
    p.cbr = false;
    p.bitrate = 40000;
    const int frames = 40, fs = FrameSamples(p);
    auto sig = Signal(48000, 1, fs * frames, 5);
    auto enc = MakeEncoder(p);
    Packets pk = EncodeAll(enc.get(), p, sig, frames);
    auto dec = MakeDecoder(p);
    int err = 0;
    OpusDecoder* rd = opus_decoder_create(48000, 1, &err);
    std::vector<int16_t> a(fs), b(fs);
    auto ref_decode = [&](const std::vector<uint8_t>& x, int fec) {
      return opus_decode(rd, x.data(), static_cast<opus_int32>(x.size()), b.data(), fs, fec);
    };
    for (int i = 0; i < frames; ++i) {
      if (i == 10 || i == 25) {
        int n = DecodeP(dec.get(), pk[i + 1], a.data(), fs, true);
        int rn = ref_decode(pk[i + 1], 1);
        CHECK(n == fs && rn == fs && std::memcmp(a.data(), b.data(), fs * 2) == 0);
        n = DecodeP(dec.get(), pk[i + 1], a.data(), fs, false);
        rn = ref_decode(pk[i + 1], 0);
        CHECK(n == fs && rn == fs && std::memcmp(a.data(), b.data(), fs * 2) == 0);
        ++i;
      } else if (i == 17) {
        int n = dec->Decode(nullptr, 0, a.data(), fs, false);
        int rn = opus_decode(rd, nullptr, 0, b.data(), fs, 0);
        CHECK(n == fs && rn == fs && std::memcmp(a.data(), b.data(), fs * 2) == 0);
      } else {
        int n = DecodeP(dec.get(), pk[i], a.data(), fs, false);
        int rn = ref_decode(pk[i], 0);
        CHECK(n == fs && rn == fs && std::memcmp(a.data(), b.data(), fs * 2) == 0);
      }
    }
    opus_decoder_destroy(rd);
    CHECK(dec->Decode(nullptr, 0, a.data(), fs, true) == OPUS_BAD_ARG);
  }
}

// Concealment at decoder complexity 0 and 5 is the same as libopus at the same complexity.
void TestDeepConceal() {
  Profile p;
  p.frame_ms = 20;
  p.cbr = false;
  p.bitrate = 40000;
  const int fs = FrameSamples(p), frames = 60;
  auto sig = Signal(48000, 1, fs * frames, 9);
  auto enc = MakeEncoder(p);
  Packets pk = EncodeAll(enc.get(), p, sig, frames);
  std::vector<int16_t> concealed[2];
  for (int cx : {0, 5}) {
    auto dec = MakeDecoder(p);
    CHECK(dec->DecoderSet(OPUS_SET_COMPLEXITY_REQUEST, cx) == OPUS_OK);
    int err = 0;
    OpusDecoder* rd = opus_decoder_create(48000, 1, &err);
    opus_decoder_ctl(rd, OPUS_SET_COMPLEXITY(cx));
    std::vector<int16_t> a(fs), b(fs);
    for (int i = 0; i < 40; ++i) {
      DecodeP(dec.get(), pk[i], a.data(), fs, false);
      opus_decode(rd, pk[i].data(), static_cast<opus_int32>(pk[i].size()), b.data(), fs, 0);
    }
    for (int k = 0; k < 3; ++k) {
      int n = dec->Decode(nullptr, 0, a.data(), fs, false);
      int rn = opus_decode(rd, nullptr, 0, b.data(), fs, 0);
      CHECK(n == fs && rn == fs && std::memcmp(a.data(), b.data(), fs * 2) == 0);
      concealed[cx ? 1 : 0].insert(concealed[cx ? 1 : 0].end(), a.begin(), a.end());
    }
    opus_decoder_destroy(rd);
  }
  std::printf("conceal at complexity 0 vs 5 differ: %s (deep_plc compiled: %d)\n",
              concealed[0] != concealed[1] ? "yes" : "no",
              webrtc::OpusStandaloneBuildInfo().deep_plc ? 1 : 0);
}

// Deep redundancy, single and burst loss.
void TestRedundancy() {
  Profile p;
  p.dred = 100;
  const int fs = FrameSamples(p), frames = 90;
  if (!webrtc::OpusStandaloneBuildInfo().redundancy) {
    auto dec = MakeDecoder(p);
    uint8_t pk[50] = {0x48};
    CHECK(dec->OfferRedundancy(pk, 50) == OPUS_UNIMPLEMENTED);
    CHECK(dec->RecoverableFrames(fs) == 0);
    int16_t pcm[2880];
    CHECK(dec->DecodeRecovered(1, fs, pcm) < 0);
    return;
  }
  auto sig = Signal(48000, 1, fs * frames, 21);
  auto enc = MakeEncoder(p);
  Packets pk = EncodeAll(enc.get(), p, sig, frames);

  for (int burst : {1, 2, 3, 5}) {
    const int lost_first = 40, carrier = lost_first + burst;
    auto dec = MakeDecoder(p);
    auto dec_plc = MakeDecoder(p);
    CHECK(dec->DecoderSet(OPUS_SET_COMPLEXITY_REQUEST, 5) == OPUS_OK);
    CHECK(dec_plc->DecoderSet(OPUS_SET_COMPLEXITY_REQUEST, 5) == OPUS_OK);
    std::vector<int16_t> out(fs);
    for (int i = 0; i < lost_first; ++i) {
      CHECK(DecodeP(dec.get(), pk[i], out.data(), fs, false) == fs);
      DecodeP(dec_plc.get(), pk[i], out.data(), fs, false);
    }
    const int before = g_process_calls.load();
    int reach = dec->OfferRedundancy(pk[carrier].data(), static_cast<int>(pk[carrier].size()));
    CHECK(reach > 0);
    CHECK(g_process_calls.load() == before);  // the neural pass is lazy
    const int frames_ok = dec->RecoverableFrames(fs);
    std::printf("redundancy burst=%d: reach %d samples (%.0f ms), %d frames of 60 ms\n", burst,
                reach, reach / 48.0, frames_ok);
    CHECK(frames_ok == std::min(reach / fs, webrtc::kOpusStandaloneMaxRecoveredFrames));
    CHECK(frames_ok >= burst);
    double err_rec = 0, err_plc = 0, e_orig = 0;
    std::vector<int16_t> rec(fs), plc(fs);
    for (int d = burst; d >= 1; --d) {  // oldest first
      CHECK(dec->DecodeRecovered(d, fs, rec.data()) == fs);
      CHECK(dec_plc->Decode(nullptr, 0, plc.data(), fs, false) == fs);
      const int idx = carrier - d;
      // The output lags the input by a fixed codec delay: compare with the best of a few lags.
      double best_rec = 1e30, best_plc = 1e30;
      for (int lag = 0; lag <= 720; lag += 24) {
        const int16_t* orig = &sig[static_cast<size_t>(idx) * fs - lag];
        best_rec = std::min(best_rec, ErrEnergy(rec.data(), orig, fs));
        best_plc = std::min(best_plc, ErrEnergy(plc.data(), orig, fs));
      }
      err_rec += best_rec;
      err_plc += best_plc;
      e_orig += Energy(&sig[static_cast<size_t>(idx) * fs], fs);
    }
    std::printf("  error vs original: recovered %.3f, concealed %.3f (of signal energy)\n",
                err_rec / e_orig, err_plc / e_orig);
    CHECK(err_rec < err_plc);
    CHECK(g_process_calls.load() == before + 1);  // once per offered packet
    CHECK(dec->DecodeRecovered(0, fs, rec.data()) == OPUS_BAD_ARG);
    CHECK(dec->DecodeRecovered(-3, fs, rec.data()) == OPUS_BAD_ARG);
    CHECK(dec->DecodeRecovered(frames_ok + 1, fs, rec.data()) == OPUS_BAD_ARG);
    CHECK(dec->DecodeRecovered(webrtc::kOpusStandaloneMaxRecoveredFrames + 1, fs, rec.data()) ==
          OPUS_BAD_ARG);
    CHECK(dec->DecodeRecovered(1, 0, rec.data()) == OPUS_BAD_ARG);
    CHECK(dec->DecodeRecovered(1, fs, nullptr) == OPUS_BAD_ARG);
    CHECK(DecodeP(dec.get(), pk[carrier], out.data(), fs, false) == fs);
    dec->ClearRedundancy();
    CHECK(dec->RecoverableFrames(fs) == 0);
    CHECK(dec->DecodeRecovered(1, fs, rec.data()) == OPUS_BAD_ARG);
  }
  {  // A second offer replaces the first; the neural pass runs again, once.
    auto dec = MakeDecoder(p);
    std::vector<int16_t> rec(fs);
    const int before = g_process_calls.load();
    CHECK(dec->OfferRedundancy(pk[30].data(), static_cast<int>(pk[30].size())) > 0);
    CHECK(dec->OfferRedundancy(pk[31].data(), static_cast<int>(pk[31].size())) > 0);
    CHECK(dec->DecodeRecovered(1, fs, rec.data()) == fs);
    CHECK(dec->DecodeRecovered(2, fs, rec.data()) == fs);
    CHECK(g_process_calls.load() == before + 1);
    CHECK(dec->OfferRedundancy(pk[32].data(), static_cast<int>(pk[32].size())) > 0);
    CHECK(dec->DecodeRecovered(1, fs, rec.data()) == fs);
    CHECK(g_process_calls.load() == before + 2);
    CHECK(dec->OfferRedundancy(pk[33].data(), static_cast<int>(pk[33].size())) > 0);
    CHECK(dec->DecoderReset() == OPUS_OK);
    CHECK(dec->RecoverableFrames(fs) == 0);
  }
  {  // A packet without redundancy.
    Profile q;
    auto e2 = MakeEncoder(q);
    Packets pk2 = EncodeAll(e2.get(), q, sig, 3);
    auto dec = MakeDecoder(q);
    CHECK(dec->OfferRedundancy(pk2[2].data(), static_cast<int>(pk2[2].size())) == 0);
    CHECK(dec->RecoverableFrames(fs) == 0);
  }
  {  // 16 kHz and 20 ms: the frame-count cap holds whatever the frame size.
    Profile q;
    q.rate = 16000;
    q.frame_ms = 20;
    q.dred = 100;
    const int f = FrameSamples(q);
    auto s2 = Signal(16000, 1, f * 80, 4);
    auto e2 = MakeEncoder(q);
    Packets pk2 = EncodeAll(e2.get(), q, s2, 80);
    auto dec = MakeDecoder(q);
    std::vector<int16_t> rec(f);
    CHECK(dec->OfferRedundancy(pk2[70].data(), static_cast<int>(pk2[70].size())) > 0);
    int fr = dec->RecoverableFrames(f);
    CHECK(fr >= 1 && fr <= webrtc::kOpusStandaloneMaxRecoveredFrames);
    CHECK(dec->DecodeRecovered(fr, f, rec.data()) == f);
    CHECK(dec->DecodeRecovered(webrtc::kOpusStandaloneMaxRecoveredFrames + 1, f, rec.data()) ==
          OPUS_BAD_ARG);
  }
}

// Hostile input: random and truncated data into decode and into the redundancy parse. The
// sanitizers are the judge; every call returns, and the guard samples stay untouched.
void TestHostile() {
  Rng rng(99);
  Profile p;
  auto dec = MakeDecoder(p);
  const int fs = 2880;
  // A buffer for the largest frame plus a tail. guard(n): nothing was written past n samples
  // (and the tail is put back for the next call).
  std::vector<int16_t> pcm(5760 + 256, 0x5a5a);
  auto guard = [&](int n) {
    bool ok = true;
    for (size_t i = n; i < pcm.size(); ++i) {
      if (pcm[i] != 0x5a5a) ok = false;
    }
    std::fill(pcm.begin(), pcm.end(), static_cast<int16_t>(0x5a5a));
    return ok;
  };
  auto guard_ok = [&]() { return guard(fs); };
  std::vector<uint8_t> junk(1400);
  for (int iter = 0; iter < 4000; ++iter) {
    int len = rng.Range(1400);
    for (int i = 0; i < len; ++i) junk[i] = static_cast<uint8_t>(rng.Next());
    if (rng.Range(4) == 0 && len > 0) junk[0] = static_cast<uint8_t>(rng.Range(256) & 0x7f);
    dec->Decode(junk.data(), len, pcm.data(), fs, rng.Range(2) != 0);
    CHECK(guard_ok());
    dec->OfferRedundancy(junk.data(), len);
    dec->DecodeRecovered(1 + rng.Range(20), fs, pcm.data());
    CHECK(guard_ok());
    dec->RecoverableFrames(1 + rng.Range(20000));
  }
  uint8_t one[1] = {0};
  for (int fsz : {-1, 0, 1, 7, 100, 2879, 5760, 5761, 20000, 1 << 30}) {
    const int n = (fsz < 0 || fsz > 5760) ? 0 : fsz;  // sizes over the limit must not write at all
    dec->Decode(one, 1, pcm.data(), fsz, false);
    CHECK(guard(n));
    dec->Decode(nullptr, 0, pcm.data(), fsz, false);
    CHECK(guard(n));
    dec->DecodeRecovered(1, fsz, pcm.data());
    CHECK(guard(n));
  }
  CHECK(dec->Decode(one, 1, nullptr, fs, false) == OPUS_BAD_ARG);
  CHECK(dec->Decode(one, -1, pcm.data(), fs, false) == OPUS_BAD_ARG);
  // The packet limit is the codec's own (61440), not one frame's: over it is refused, at it libopus answers.
  {
    std::vector<uint8_t> big(webrtc::kOpusStandaloneMaxPacketBytes + 1, 0);
    CHECK(dec->Decode(big.data(), static_cast<int>(big.size()), pcm.data(), fs, false) ==
          OPUS_BAD_ARG);
    CHECK(guard_ok());
    CHECK(dec->Decode(big.data(), webrtc::kOpusStandaloneMaxPacketBytes, pcm.data(), fs, false) ==
          OPUS_INVALID_PACKET);  // a single 61 kB frame is no packet; libopus says so
    CHECK(guard_ok());
    CHECK(dec->OfferRedundancy(big.data(), static_cast<int>(big.size())) == OPUS_BAD_ARG ||
          !webrtc::OpusStandaloneBuildInfo().redundancy);
  }
  CHECK(dec->OfferRedundancy(nullptr, 5) == OPUS_BAD_ARG ||
        !webrtc::OpusStandaloneBuildInfo().redundancy);
  CHECK(dec->OfferRedundancy(one, 0) == OPUS_BAD_ARG ||
        !webrtc::OpusStandaloneBuildInfo().redundancy);
  CHECK(dec->OfferRedundancy(one, -7) == OPUS_BAD_ARG ||
        !webrtc::OpusStandaloneBuildInfo().redundancy);
  CHECK(guard_ok());

  if (webrtc::OpusStandaloneBuildInfo().redundancy) {
    // Real packets with redundancy, cut at every length, and with bits flipped.
    Profile q;
    q.dred = 100;
    auto sig = Signal(48000, 1, FrameSamples(q) * 40, 33);
    auto enc = MakeEncoder(q);
    Packets pk = EncodeAll(enc.get(), q, sig, 40);
    const auto& real = pk[35];
    for (size_t cut = 1; cut <= real.size(); ++cut) {
      dec->OfferRedundancy(real.data(), static_cast<int>(cut));
      int fr = dec->RecoverableFrames(fs);
      if (fr > 0) dec->DecodeRecovered(1 + rng.Range(fr), fs, pcm.data());
      dec->Decode(real.data(), static_cast<int>(cut), pcm.data(), fs, false);
      CHECK(guard_ok());
    }
    for (int iter = 0; iter < 3000; ++iter) {
      std::vector<uint8_t> m(real);
      int flips = 1 + rng.Range(4);
      for (int f = 0; f < flips; ++f)
        m[rng.Range(static_cast<int>(m.size()))] ^= static_cast<uint8_t>(1 << rng.Range(8));
      dec->OfferRedundancy(m.data(), static_cast<int>(m.size()));
      int fr = dec->RecoverableFrames(fs);
      CHECK(fr >= 0 && fr <= webrtc::kOpusStandaloneMaxRecoveredFrames);
      if (fr > 0) dec->DecodeRecovered(1 + rng.Range(fr), fs, pcm.data());
      CHECK(guard_ok());
    }
  }
  auto enc = MakeEncoder(p);
  std::vector<int16_t> in(fs, 100);
  std::vector<uint8_t> out(webrtc::kOpusStandaloneMaxEncodeBytes + 100);
  CHECK(enc->Encode(nullptr, fs, out.data(), 100) == OPUS_BAD_ARG);
  CHECK(enc->Encode(in.data(), fs, nullptr, 100) == OPUS_BAD_ARG);
  CHECK(enc->Encode(in.data(), 0, out.data(), 100) == OPUS_BAD_ARG);
  CHECK(enc->Encode(in.data(), -5, out.data(), 100) == OPUS_BAD_ARG);
  CHECK(enc->Encode(in.data(), fs, out.data(), 0) == OPUS_BAD_ARG);
  CHECK(enc->Encode(in.data(), fs, out.data(), webrtc::kOpusStandaloneMaxEncodeBytes + 1) ==
        OPUS_BAD_ARG);
  CHECK(enc->Encode(in.data(), 5761, out.data(), 100) == OPUS_BAD_ARG);
  CHECK(enc->Encode(in.data(), 101, out.data(), 100) < 0);  // not a legal Opus frame length
}

// The engine's call codec and the stand-alone codec share nothing, in both directions.
void TestIndependence() {
  Profile p;
  p.dred = webrtc::OpusStandaloneBuildInfo().redundancy ? 100 : 0;
  const int fs = FrameSamples(p), frames = 50;
  auto sig = Signal(48000, 1, fs * frames, 77);

  OpusEncoder* ref = RefEncoder(p);
  Packets want = EncodeAllRef(ref, p, sig, frames);
  opus_encoder_destroy(ref);
  {
    auto e = MakeEncoder(p);
    CHECK(EncodeAll(e.get(), p, sig, frames) == want);
  }
  // Every process-wide call setting flipped; the stand-alone codec is built and run after it.
  webrtc::qaudion::SetOpusDredDuration(100);
  webrtc::qaudion::SetOpusEncoderComplexity(2);
  webrtc::qaudion::SetOpusDecoderComplexity(1);
  webrtc::qaudion::SetOpusMinPacketLossPercent(20);
  webrtc::qaudion::SetOpusLossPolicySw3(true);
  webrtc::qaudion::SetOpusEncoderMaxPlaybackRate(8000);
  {
    auto e = MakeEncoder(p);
    CHECK(EncodeAll(e.get(), p, sig, frames) == want);
    auto d = MakeDecoder(p);  // libopus' own decoder complexity, not the engine's override of 1
    int err = 0;
    OpusDecoder* rd = opus_decoder_create(48000, 1, &err);
    int32_t a = -1;
    opus_int32 b = -2;
    CHECK(d->DecoderGet(OPUS_GET_COMPLEXITY_REQUEST, &a) == OPUS_OK);
    opus_decoder_ctl(rd, OPUS_GET_COMPLEXITY(&b));
    CHECK(a == b);
    opus_decoder_destroy(rd);
  }
  webrtc::qaudion::SetOpusDredDuration(0);
  {
    auto e = MakeEncoder(p);
    CHECK(EncodeAll(e.get(), p, sig, frames) == want);
  }

  // The engine path with its redundancy on, alone and with a stand-alone encoder (redundancy
  // toggling, other settings) running between its frames: same bytes, same counters.
  auto run_engine = [&](bool with_standalone, Packets* packets, std::string* stats) {
    webrtc::qaudion::SetOpusDredDuration(p.dred ? 100 : 0);
    webrtc::qaudion::SetOpusEncoderComplexity(-1);
    webrtc::qaudion::SetOpusDecoderComplexity(-1);
    webrtc::qaudion::SetOpusMinPacketLossPercent(0);
    webrtc::qaudion::SetOpusLossPolicySw3(false);
    webrtc::qaudion::SetOpusEncoderMaxPlaybackRate(-1);
    OpusEncInst* eng = nullptr;
    CHECK(WebRtcOpus_EncoderCreate(&eng, 1, 0, 48000) == 0);
    CHECK(WebRtcOpus_SetBitRate(eng, 32000) == 0);
    // What AudioEncoderOpusImpl does with the process-wide setting (P25): the encoder takes the
    // setting, and every encoded frame is counted. In the host test the two calls are made here.
    CHECK(WebRtcOpus_SetDredDuration(eng, webrtc::qaudion::OpusDredDuration()) == 0 || !p.dred);
    std::unique_ptr<OpusStandalone> sa;
    Profile q;
    q.frame_ms = 20;
    q.complexity = 3;
    q.bitrate = 24000;
    q.dred = p.dred;
    std::vector<int16_t> sig2 = Signal(48000, 1, 960 * frames, 5);
    if (with_standalone) sa = MakeEncoder(q);
    std::vector<uint8_t> buf(4000), buf2(4000);
    packets->clear();
    for (int i = 0; i < frames; ++i) {
      int n = WebRtcOpus_Encode(eng, &sig[static_cast<size_t>(i) * fs], fs, 4000, buf.data());
      CHECK(n > 0);
      packets->emplace_back(buf.begin(), buf.begin() + (n > 0 ? n : 0));
      webrtc::qaudion::NoteOpusDredTx(p.dred > 0, 0);
      if (sa) {
        sa->EncoderSet(OPUS_SET_DRED_DURATION_REQUEST, (i % 2) ? 100 : 0);
        CHECK(sa->Encode(&sig2[static_cast<size_t>(i) * 960], 960, buf2.data(), 4000) > 0);
      }
    }
    WebRtcOpus_EncoderFree(eng);
    *stats = webrtc::qaudion::OpusDredStats();
  };
  auto field = [](const std::string& s, const std::string& k) -> long long {
    size_t i = s.find(k + "=");
    if (i == std::string::npos) return -1;
    return std::atoll(s.c_str() + i + k.size() + 1);
  };
  Packets e1, e2;
  std::string s0 = webrtc::qaudion::OpusDredStats(), s1, s2;
  run_engine(false, &e1, &s1);
  run_engine(true, &e2, &s2);
  CHECK(e1 == e2);
  const long long run1 = field(s1, "tx_packets") - field(s0, "tx_packets");
  const long long run2 = field(s2, "tx_packets") - field(s1, "tx_packets");
  const long long with1 = field(s1, "tx_with") - field(s0, "tx_with");
  const long long with2 = field(s2, "tx_with") - field(s1, "tx_with");
  std::printf("engine counters: tx_packets run1 +%lld, run2 +%lld; tx_with run1 +%lld, run2 +%lld\n",
              run1, run2, with1, with2);
  CHECK(run1 == frames && run2 == frames);  // the stand-alone encoder's frames are in no counter
  CHECK(with1 == with2);
  {  // A stand-alone encoder and decoder alone leave the whole stats line untouched.
    const std::string before = webrtc::qaudion::OpusDredStats();
    auto e = MakeEncoder(p);
    Packets pk = EncodeAll(e.get(), p, sig, 8);
    auto d = MakeDecoder(p);
    std::vector<int16_t> o(fs);
    for (auto& x : pk) DecodeP(d.get(), x, o.data(), fs, false);
    d->OfferRedundancy(pk[7].data(), static_cast<int>(pk[7].size()));
    if (d->RecoverableFrames(fs) > 0) d->DecodeRecovered(1, fs, o.data());
    CHECK(webrtc::qaudion::OpusDredStats() == before);
  }
}

// Many instances alive at once, interleaved, each bit-exact against its own reference.
void TestManyInstances() {
  const int n = 48;
  Profile p;
  p.frame_ms = 20;
  const int fs = FrameSamples(p), frames = 20;
  std::vector<std::unique_ptr<OpusStandalone>> encs, decs;
  std::vector<OpusEncoder*> refs;
  std::vector<OpusDecoder*> rdec;
  std::vector<std::vector<int16_t>> sigs;
  for (int i = 0; i < n; ++i) {
    Profile q = p;
    q.bitrate = 16000 + 1000 * i;
    q.complexity = i % 11;
    encs.push_back(MakeEncoder(q));
    refs.push_back(RefEncoder(q));
    decs.push_back(MakeDecoder(q));
    int e = 0;
    rdec.push_back(opus_decoder_create(48000, 1, &e));
    sigs.push_back(Signal(48000, 1, fs * frames, 100 + i));
  }
  std::vector<uint8_t> a(4000), b(4000);
  std::vector<int16_t> pa(fs), pb(fs);
  for (int f = 0; f < frames; ++f) {
    for (int i = 0; i < n; ++i) {
      const int16_t* in = &sigs[i][static_cast<size_t>(f) * fs];
      int x = encs[i]->Encode(in, fs, a.data(), 4000);
      int y = opus_encode(refs[i], in, fs, b.data(), 4000);
      CHECK(x == y && x > 0 && std::memcmp(a.data(), b.data(), x) == 0);
      int dx = decs[i]->Decode(a.data(), x, pa.data(), fs, false);
      int dy = opus_decode(rdec[i], b.data(), y, pb.data(), fs, 0);
      CHECK(dx == fs && dy == fs && std::memcmp(pa.data(), pb.data(), fs * 2) == 0);
    }
  }
  for (auto* r : refs) opus_encoder_destroy(r);
  for (auto* r : rdec) opus_decoder_destroy(r);
}

// The encoder on one thread, the decoder of the same object on another; two objects on two threads.
void TestThreads() {
  Profile p;
  p.frame_ms = 20;
  p.bitrate = 24000;
  const int fs = FrameSamples(p), frames = 150;
  auto sig = Signal(48000, 1, fs * frames, 8);
  int err = 0;
  auto both = OpusStandalone::Create(48000, 1, OPUS_APPLICATION_VOIP, true, true, 0, &err);
  CHECK(both != nullptr);
  Configure(both.get(), p);
  OpusEncoder* ref = RefEncoder(p);
  Packets want = EncodeAllRef(ref, p, sig, frames);
  opus_encoder_destroy(ref);
  std::atomic<int> produced{0}, failures{0};
  std::vector<std::vector<uint8_t>> slots(frames);
  std::thread enc_thread([&] {
    std::vector<uint8_t> buf(4000);
    for (int i = 0; i < frames; ++i) {
      int n = both->Encode(&sig[static_cast<size_t>(i) * fs], fs, buf.data(), 4000);
      if (n <= 0) failures++;
      slots[i].assign(buf.begin(), buf.begin() + (n > 0 ? n : 0));
      produced.store(i + 1, std::memory_order_release);
    }
  });
  std::thread dec_thread([&] {
    std::vector<int16_t> pcm(fs);
    int i = 0;
    while (i < frames) {
      if (produced.load(std::memory_order_acquire) <= i) {
        std::this_thread::yield();
        continue;
      }
      if (DecodeP(both.get(), slots[i], pcm.data(), fs, false) != fs) failures++;
      ++i;
    }
  });
  enc_thread.join();
  dec_thread.join();
  CHECK(failures.load() == 0);
  CHECK(Packets(slots.begin(), slots.end()) == want);
  std::atomic<int> bad{0};
  auto worker = [&](int seed) {
    Profile q = p;
    q.bitrate = 20000 + seed * 1000;
    auto e = MakeEncoder(q);
    OpusEncoder* r = RefEncoder(q);
    auto s = Signal(48000, 1, fs * 100, seed);
    if (EncodeAll(e.get(), q, s, 100) != EncodeAllRef(r, q, s, 100)) bad++;
    opus_encoder_destroy(r);
  };
  std::thread t1(worker, 1), t2(worker, 2);
  t1.join();
  t2.join();
  CHECK(bad.load() == 0);
}

// A packet is not one frame: at high bit rates the encoder produces packets with several coded frames
// (60 ms at 300 kbit/s CBR is 2250 bytes), which are longer than 1275 bytes. The codec must decode
// and offer what it produces, and refuse only what is over its own limit.
void TestLargePackets() {
  static_assert(webrtc::kOpusStandaloneMaxPacketBytes >= 48 * 1275,
                "the limit covers 48 coded frames of 1275 bytes");
  static_assert(webrtc::kOpusStandaloneMaxEncodeBytes == webrtc::kOpusStandaloneMaxPacketBytes,
                "encode and decode limits agree");
  Profile p;
  p.bitrate = 300000;
  const int fs = FrameSamples(p), frames = 8;
  auto sig = Signal(48000, 1, fs * frames, 91);
  auto enc = MakeEncoder(p);
  auto dec = MakeDecoder(p);
  // Plain libopus, same settings: the packets must be byte for byte the same and as long.
  OpusEncoder* ref = RefEncoder(p);
  std::vector<uint8_t> out(webrtc::kOpusStandaloneMaxEncodeBytes), want(out.size());
  std::vector<int16_t> pcm(fs), pcm_ref(fs);
  OpusDecoder* rdec = nullptr;
  int derr = 0;
  rdec = opus_decoder_create(48000, 1, &derr);
  CHECK(rdec && derr == OPUS_OK);
  int largest = 0;
  for (int i = 0; i < frames; ++i) {
    const int n = enc->Encode(&sig[static_cast<size_t>(i) * fs], fs, out.data(),
                              static_cast<int>(out.size()));
    const int m = opus_encode(ref, &sig[static_cast<size_t>(i) * fs], fs, want.data(),
                              static_cast<int>(want.size()));
    CHECK(n > 0 && n == m && std::memcmp(out.data(), want.data(), n > 0 ? n : 0) == 0);
    largest = std::max(largest, n);
    // Decoded by the codec and by plain libopus: the same samples.
    CHECK(dec->Decode(out.data(), n, pcm.data(), fs, false) == fs);
    CHECK(opus_decode(rdec, want.data(), m, pcm_ref.data(), fs, 0) == fs);
    CHECK(pcm == pcm_ref);
    if (webrtc::OpusStandaloneBuildInfo().redundancy) {
      CHECK(dec->OfferRedundancy(out.data(), n) >= 0);
    }
  }
  CHECK(largest > 1275);
  CHECK(largest < webrtc::kOpusStandaloneMaxPacketBytes);
  // The output buffer may be as big as the limit and no bigger.
  CHECK(enc->Encode(sig.data(), fs, out.data(), webrtc::kOpusStandaloneMaxEncodeBytes) > 0);
  CHECK(enc->Encode(sig.data(), fs, out.data(), webrtc::kOpusStandaloneMaxEncodeBytes + 1) ==
        OPUS_BAD_ARG);
  opus_encoder_destroy(ref);
  opus_decoder_destroy(rdec);
}

// A reset decoder forgets what it heard and the offer, and keeps its settings (libopus' reset).
void TestDecoderResetKeepsSettings() {
  Profile p;
  auto dec = MakeDecoder(p);
  CHECK(dec->DecoderSet(OPUS_SET_COMPLEXITY_REQUEST, 7) == OPUS_OK);
  CHECK(dec->DecoderSet(OPUS_SET_GAIN_REQUEST, 256) == OPUS_OK);
  CHECK(dec->DecoderReset() == OPUS_OK);
  int32_t v = -1;
  CHECK(dec->DecoderGet(OPUS_GET_COMPLEXITY_REQUEST, &v) == OPUS_OK && v == 7);
  CHECK(dec->DecoderGet(OPUS_GET_GAIN_REQUEST, &v) == OPUS_OK && v == 256);
  // The decoder controls the interface documents are accepted, others are not.
  CHECK(dec->DecoderSet(OPUS_SET_PHASE_INVERSION_DISABLED_REQUEST, 1) == OPUS_OK);
  CHECK(dec->DecoderGet(OPUS_GET_PHASE_INVERSION_DISABLED_REQUEST, &v) == OPUS_OK && v == 1);
  CHECK(dec->DecoderGet(OPUS_GET_PITCH_REQUEST, &v) == OPUS_OK);
  CHECK(dec->DecoderGet(OPUS_GET_BANDWIDTH_REQUEST, &v) == OPUS_OK);
  CHECK(dec->DecoderGet(OPUS_GET_SAMPLE_RATE_REQUEST, &v) == OPUS_OK && v == 48000);
  CHECK(dec->DecoderGet(OPUS_GET_LAST_PACKET_DURATION_REQUEST, &v) == OPUS_OK);
  CHECK(dec->DecoderSet(OPUS_SET_BITRATE_REQUEST, 1) == OPUS_UNIMPLEMENTED);
  CHECK(dec->DecoderGet(OPUS_GET_FINAL_RANGE_REQUEST, &v) == OPUS_UNIMPLEMENTED);
}

// Create and destroy in a loop (the leak checker of the sanitizer is the judge); reset.
void TestLifecycle() {
  Profile p;
  for (int i = 0; i < 3000; ++i) {
    int err = 0;
    auto c = OpusStandalone::Create(i % 2 ? 16000 : 48000, 1 + (i % 2), OPUS_APPLICATION_VOIP,
                                    i % 3 != 0, i % 3 != 1 || i % 5 == 0, 0, &err);
    if (!c) {
      CHECK(err < 0);
      continue;
    }
    if (c->has_encoder()) {
      int32_t v;
      c->EncoderGet(OPUS_GET_BITRATE_REQUEST, &v);
    }
    if (c->has_decoder() && (i % 7 == 0)) {
      uint8_t pk[4] = {0x48, 0, 0, 0};
      c->OfferRedundancy(pk, 4);
    }
  }
  auto e = MakeEncoder(p);
  auto sig = Signal(48000, 1, FrameSamples(p) * 3, 2);
  Packets a = EncodeAll(e.get(), p, sig, 3);
  CHECK(e->EncoderReset() == OPUS_OK);
  int32_t v = 0;
  CHECK(e->EncoderGet(OPUS_GET_BITRATE_REQUEST, &v) == OPUS_OK && v == 32000);
  CHECK(EncodeAll(e.get(), p, sig, 3) == a);  // a reset encoder starts from scratch again
}

// The control entry points take a request number and an integer. A SET request never gets a pointer and a
// GET request never gets an integer: each number is in exactly one list, for one direction, and everything
// else is OPUS_UNIMPLEMENTED without reaching libopus. Sweep of every number 0..20000 (plus negatives and the
// int32 extremes) with awkward values, in both directions, on an encoder and on a decoder.
void TestControlSweep() {
  Profile p;
  auto e = MakeEncoder(p);
  auto d = MakeDecoder(p);
  const int enc_set[] = {4000, 4002, 4004, 4006, 4008, 4010, 4012, 4014, 4016, 4020, 4022, 4024, 4036, 4040, 4042, 4046, 4050};
  const int enc_get[] = {4001, 4003, 4005, 4007, 4009, 4011, 4013, 4015, 4017, 4021, 4023, 4025, 4037, 4041, 4043, 4047, 4051};
  const int dec_set[] = {4010, 4034, 4046};
  const int dec_get[] = {4009, 4011, 4029, 4033, 4039, 4045, 4047};
  auto in = [](const int* a, size_t n, int r) {
    for (size_t i = 0; i < n; ++i) if (a[i] == r) return true;
    return false;
  };
  std::vector<int> reqs;
  for (int r = -300; r <= 20000; ++r) reqs.push_back(r);
  for (int r : {INT32_MIN, INT32_MIN + 1, INT32_MAX, INT32_MAX - 1, 4002 + 65536, 4002 - 65536}) reqs.push_back(r);
  const int32_t vals[] = {0, 1, -1, 2, 5006, 100, 101, INT32_MAX, INT32_MIN, 123456789, -32769, 32768};
  long calls = 0, wrong = 0;
  const bool has_dred = webrtc::OpusStandaloneBuildInfo().redundancy;
  for (int r : reqs) {
    for (int32_t v : vals) {
      int32_t out = 0x5a5a5a5a;
      const bool es = in(enc_set, sizeof(enc_set) / sizeof(int), r), eg = in(enc_get, sizeof(enc_get) / sizeof(int), r);
      const bool ds = in(dec_set, sizeof(dec_set) / sizeof(int), r), dg = in(dec_get, sizeof(dec_get) / sizeof(int), r);
      const int a = e->EncoderSet(r, v);
      const int b = e->EncoderGet(r, &out);
      const int c = d->DecoderSet(r, v);
      const int f = d->DecoderGet(r, &out);
      calls += 4;
      if (!es && a != OPUS_UNIMPLEMENTED) ++wrong;
      if (!eg && b != OPUS_UNIMPLEMENTED) ++wrong;
      if (!ds && c != OPUS_UNIMPLEMENTED) ++wrong;
      if (!dg && f != OPUS_UNIMPLEMENTED) ++wrong;
      // a listed request must reach libopus (the redundancy requests answer UNIMPLEMENTED from libopus itself
      // when the library is built without it)
      const bool dred_req = (r == OPUS_SET_DRED_DURATION_REQUEST || r == OPUS_GET_DRED_DURATION_REQUEST);
      if (es && a == OPUS_UNIMPLEMENTED && !(dred_req && !has_dred)) ++wrong;
      if (eg && b == OPUS_UNIMPLEMENTED && !(dred_req && !has_dred)) ++wrong;
      if (ds && c == OPUS_UNIMPLEMENTED) ++wrong;
      if (dg && f == OPUS_UNIMPLEMENTED) ++wrong;
    }
  }
  std::printf("[ctl sweep] %ld calls, %ld unexpected\n", calls, wrong);
  CHECK(wrong == 0);
  // Range edges: libopus refuses a value just outside (negative code), takes the edge.
  auto edge = [&](int req, int lo, int hi) {
    auto x = MakeEncoder(p);
    CHECK(x->EncoderSet(req, lo) == OPUS_OK);
    CHECK(x->EncoderSet(req, hi) == OPUS_OK);
    CHECK(x->EncoderSet(req, hi + 1) < 0);
    CHECK(x->EncoderSet(req, lo - 1) < 0);
  };
  edge(OPUS_SET_COMPLEXITY_REQUEST, 0, 10);
  edge(OPUS_SET_PACKET_LOSS_PERC_REQUEST, 0, 100);
  edge(OPUS_SET_INBAND_FEC_REQUEST, 0, 2);
  edge(OPUS_SET_VBR_REQUEST, 0, 1);
  edge(OPUS_SET_DTX_REQUEST, 0, 1);
  edge(OPUS_SET_LSB_DEPTH_REQUEST, 8, 24);
  edge(OPUS_SET_MAX_BANDWIDTH_REQUEST, OPUS_BANDWIDTH_NARROWBAND, OPUS_BANDWIDTH_FULLBAND);
  if (has_dred) edge(OPUS_SET_DRED_DURATION_REQUEST, 0, 104);  // libopus takes up to 104 units (DRED_MAX_FRAMES); the callers use 0..100
  auto dd = MakeDecoder(p);
  CHECK(dd->DecoderSet(OPUS_SET_COMPLEXITY_REQUEST, 10) == OPUS_OK && dd->DecoderSet(OPUS_SET_COMPLEXITY_REQUEST, 11) < 0);
  CHECK(dd->DecoderSet(OPUS_SET_GAIN_REQUEST, 32767) == OPUS_OK && dd->DecoderSet(OPUS_SET_GAIN_REQUEST, 32768) < 0);
  CHECK(dd->DecoderSet(OPUS_SET_GAIN_REQUEST, -32768) == OPUS_OK && dd->DecoderSet(OPUS_SET_GAIN_REQUEST, -32769) < 0);
}

}  // namespace

int main() {
  std::printf("build: %s\n", webrtc::OpusStandaloneBuildInfo().Line().c_str());
  TestBuildInfo();
  TestCreateErrors();
  TestControlWhitelist();
  TestControlSweep();
  TestRoundTrip();
  TestStereo();
  TestCbrSizes();
  TestFecAndConceal();
  TestDeepConceal();
  TestRedundancy();
  TestHostile();
  TestLargePackets();
  TestDecoderResetKeepsSettings();
  TestIndependence();
  TestManyInstances();
  TestThreads();
  TestLifecycle();
  std::printf("standalone host tests: %d checks, %d failed\n", g_checks, g_failed);
  return g_failed ? 1 : 0;
}
