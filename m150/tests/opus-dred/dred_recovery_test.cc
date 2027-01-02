// Host test of the DRED recovery core (opus_dred_recovery.{h,cc}) against
// libopus 1.6.1 built with DRED. No WebRTC code is involved.
//
//   dred_recovery_test run              all checks
//   dred_recovery_test dump <dir>       write the streams the no-DRED
//                                       cross-check (ref_nodred) reads
//
// Wire configuration of the engine: 48 kHz mono, VoIP, 32 kbit/s constant
// bitrate, 60 ms packets (240 bytes), loss hint 10, in-band FEC off, DRED
// duration 100 (1 s requested).

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <list>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "modules/audio_coding/codecs/opus/opus_dred_recovery.h"
#include "modules/audio_coding/neteq/recovered_frame_budget.h"
#include "third_party/opus/src/include/opus.h"

using webrtc::OpusDredProbe;
using webrtc::OpusDredRecovery;
using webrtc::EvictOldestRecoveredFrame;
using webrtc::RecoveredFramesToKeep;
using webrtc::kRecoveredFramesMaxPerPacket;
using webrtc::kRecoveredFramesReserveSlots;

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(cond)                                                       \
  do {                                                                    \
    ++g_checks;                                                           \
    if (!(cond)) {                                                        \
      ++g_failures;                                                       \
      std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);       \
    }                                                                     \
  } while (0)

#define CHECK_RANGE(v, lo, hi)                                              \
  do {                                                                      \
    ++g_checks;                                                             \
    const double v_ = static_cast<double>(v);                               \
    if (!(v_ >= (lo) && v_ <= (hi))) {                                      \
      ++g_failures;                                                         \
      std::printf("  FAIL %s:%d: %s = %g not in [%g, %g]\n", __FILE__,      \
                  __LINE__, #v, v_, static_cast<double>(lo),                \
                  static_cast<double>(hi));                                 \
    }                                                                       \
  } while (0)

constexpr int kFs = 48000;
constexpr int kFrame = 2880;  // 60 ms
constexpr int kPacketBytes = 240;

struct Rng {
  uint64_t s;
  explicit Rng(uint64_t seed) : s(seed * 0x9E3779B97F4A7C15ull + 1) {}
  uint32_t Next() {
    s ^= s << 13;
    s ^= s >> 7;
    s ^= s << 17;
    return static_cast<uint32_t>(s >> 16);
  }
  double Uniform() { return (Next() & 0xFFFFFF) / 16777216.0; }
};

// A speech-like test signal: voiced segments (harmonics of a gliding pitch
// through three formant resonators) separated by short pauses, with some
// noise. Synthetic on purpose: the test data carries no recorded speech.
std::vector<int16_t> MakeSignal(double seconds, uint64_t seed) {
  const int n = static_cast<int>(seconds * kFs);
  std::vector<int16_t> out(n);
  Rng rng(seed);
  double phase = 0;
  double z1[3] = {0, 0, 0}, z2[3] = {0, 0, 0};
  const double fc[3] = {700, 1250, 2600};
  const double bw[3] = {90, 110, 160};
  double a1[3], a2[3];
  for (int k = 0; k < 3; ++k) {
    const double r = std::exp(-M_PI * bw[k] / kFs);
    a1[k] = -2 * r * std::cos(2 * M_PI * fc[k] / kFs);
    a2[k] = r * r;
  }
  for (int i = 0; i < n; ++i) {
    const double t = static_cast<double>(i) / kFs;
    // Syllables of 0.35 s, 75 % voiced.
    const double syl = std::fmod(t, 0.35) / 0.35;
    const double env = syl < 0.75 ? std::sin(M_PI * syl / 0.75) : 0.0;
    const double f0 = 110 + 40 * std::sin(2 * M_PI * 0.7 * t) +
                      15 * std::sin(2 * M_PI * 3.1 * t);
    phase += 2 * M_PI * f0 / kFs;
    // Glottal-ish pulse train: sawtooth-like excitation.
    double exc = 0;
    for (int h = 1; h <= 24; ++h) {
      exc += std::sin(h * phase) / h;
    }
    exc += 0.02 * (rng.Uniform() - 0.5);
    double y = 0;
    double x = exc;
    for (int k = 0; k < 3; ++k) {
      const double o = x - a1[k] * z1[k] - a2[k] * z2[k];
      z2[k] = z1[k];
      z1[k] = o;
      y += o * (k == 0 ? 1.0 : 0.6);
    }
    const double v = y * env * 1800.0 + (rng.Uniform() - 0.5) * 20.0;
    out[i] = static_cast<int16_t>(std::max(-30000.0, std::min(30000.0, v)));
  }
  return out;
}

struct Stream {
  std::vector<std::vector<uint8_t>> packets;
};

// Encodes `signal` with the wire configuration above. dred_units = 0 leaves
// DRED off (and the library default of everything else untouched).
Stream Encode(const std::vector<int16_t>& signal, int dred_units) {
  int err = 0;
  OpusEncoder* enc = opus_encoder_create(kFs, 1, OPUS_APPLICATION_VOIP, &err);
  opus_encoder_ctl(enc, OPUS_SET_BITRATE(32000));
  opus_encoder_ctl(enc, OPUS_SET_VBR(0));
  opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY(9));
  opus_encoder_ctl(enc, OPUS_SET_INBAND_FEC(0));
  opus_encoder_ctl(enc, OPUS_SET_PACKET_LOSS_PERC(10));
  if (dred_units > 0) {
    opus_encoder_ctl(enc, OPUS_SET_DRED_DURATION(dred_units));
  }
  Stream s;
  const size_t count = signal.size() / kFrame;
  for (size_t i = 0; i < count; ++i) {
    std::vector<uint8_t> p(1500);
    const int len = opus_encode(enc, &signal[i * kFrame], kFrame, p.data(),
                                static_cast<opus_int32>(p.size()));
    if (len < 0) {
      std::printf("encode failed %d\n", len);
      std::exit(2);
    }
    p.resize(len);
    s.packets.push_back(std::move(p));
  }
  opus_encoder_destroy(enc);
  return s;
}

OpusDecoder* NewDecoder(int fs) {
  int err = 0;
  OpusDecoder* dec = opus_decoder_create(fs, 1, &err);
  opus_decoder_ctl(dec, OPUS_SET_COMPLEXITY(7));
  return dec;
}

std::vector<int16_t> DecodeAll(const Stream& s, int fs) {
  OpusDecoder* dec = NewDecoder(fs);
  const int frame = kFrame * fs / kFs;
  std::vector<int16_t> out;
  std::vector<int16_t> buf(frame);
  for (const auto& p : s.packets) {
    const int n = opus_decode(dec, p.data(), static_cast<opus_int32>(p.size()),
                              buf.data(), frame, 0);
    if (n != frame) {
      std::printf("decode failed %d\n", n);
      std::exit(2);
    }
    out.insert(out.end(), buf.begin(), buf.begin() + n);
  }
  opus_decoder_destroy(dec);
  return out;
}

double Energy(const int16_t* x, int n) {
  double e = 0;
  for (int i = 0; i < n; ++i) e += static_cast<double>(x[i]) * x[i];
  return e;
}

// Absolute level difference in dB between a frame and its reference. The
// recovered audio is re-synthesised by a vocoder, so it does not follow the
// waveform of the original (a waveform SNR is about 0 dB for concealment and
// recovery alike); the level of the frame is what tells "something sensible
// was played" from silence or a blow-up.
double LevelErrorDb(const int16_t* ref, const int16_t* test, int n) {
  const double a = Energy(ref, n) + 1.0;
  const double b = Energy(test, n) + 1.0;
  return std::fabs(10 * std::log10(b / a));
}

struct RunResult {
  webrtc::OpusDredRxCounters c;
  int lost = 0;           // frames the channel dropped
  int lost_recoverable = 0;  // dropped frames that have a later packet
  int recovered = 0;      // frames played from redundancy
  int concealed = 0;      // dropped frames filled by plain concealment
  double snr_recovered = 0, snr_concealed = 0;  // mean level error (dB) over active frames
  int n_snr_rec = 0, n_snr_plc = 0;
  std::vector<int16_t> out;
};

// A receiver that behaves like the jitter buffer for the purpose of the
// recovery: no delay, frames played in time order, recovered frames decoded
// before the packet that follows them, everything else concealed.
RunResult RunChannel(const Stream& s,
                     const std::vector<bool>& drop,
                     int fs,
                     uint32_t first_timestamp,
                     const std::vector<int16_t>* reference) {
  RunResult r;
  const int frame = kFrame * fs / kFs;
  OpusDecoder* dec = NewDecoder(fs);
  OpusDredRecovery rec(fs);
  std::vector<int16_t> buf(frame);
  std::vector<int16_t> ref_dec;
  if (reference) ref_dec = *reference;
  // The newest packet index that arrived, to know what is "recoverable".
  int last_arrived = -1;
  for (size_t i = 0; i < drop.size(); ++i) {
    if (!drop[i]) last_arrived = static_cast<int>(i);
  }
  for (size_t i = 0; i < s.packets.size(); ++i) {
    if (drop[i]) {
      ++r.lost;
      if (static_cast<int>(i) < last_arrived) ++r.lost_recoverable;
      continue;
    }
    const uint32_t ts = first_timestamp + static_cast<uint32_t>(i) * frame;
    OpusDredRecovery::Result res = rec.OnPacket(
        s.packets[i].data(), s.packets[i].size(), ts, frame);
    // Conceal what the redundancy does not cover, oldest first, then the
    // recovered frames, then the packet.
    size_t next_expected = 0;
    int missing_before = res.missing_frames;
    if (missing_before == 0 && i > 0 && drop[i - 1]) {
      // A gap the recovery did not report (not a whole number of frames).
      missing_before = 0;
    }
    (void)next_expected;
    // Frames missing before this packet, as indices.
    int first_missing_index = static_cast<int>(i) - res.missing_frames;
    std::vector<bool> covered(res.missing_frames, false);
    for (const auto& f : res.frames) {
      const int idx = static_cast<int>(
          (f.timestamp - (ts - res.missing_frames * frame)) / frame);
      covered[idx] = true;
    }
    size_t fi = 0;
    for (int k = 0; k < res.missing_frames; ++k) {
      const int index = first_missing_index + k;
      if (covered[k]) {
        const auto& f = res.frames[fi++];
        const int n = rec.Decode(dec, res.parsed.get(), f.fate,
                                 f.offset_samples, buf.data(), frame);
        CHECK(n == frame);
        ++r.recovered;
        if (reference && n == frame) {
          const int16_t* ref = &ref_dec[static_cast<size_t>(index) * frame];
          if (Energy(ref, frame) > 1e6) {
            r.snr_recovered += LevelErrorDb(ref, buf.data(), frame);
            ++r.n_snr_rec;
          }
        }
        r.out.insert(r.out.end(), buf.begin(), buf.begin() + frame);
      } else {
        const int n = opus_decode(dec, nullptr, 0, buf.data(), frame, 0);
        CHECK(n == frame);
        ++r.concealed;
        if (reference && n == frame) {
          const int16_t* ref = &ref_dec[static_cast<size_t>(index) * frame];
          if (Energy(ref, frame) > 1e6) {
            r.snr_concealed += LevelErrorDb(ref, buf.data(), frame);
            ++r.n_snr_plc;
          }
        }
        r.out.insert(r.out.end(), buf.begin(), buf.begin() + frame);
      }
    }
    for (auto& f : res.frames) rec.OnFrameDestroyed(f.fate);
    const int n = opus_decode(dec, s.packets[i].data(),
                              static_cast<opus_int32>(s.packets[i].size()),
                              buf.data(), frame, 0);
    CHECK(n == frame);
    r.out.insert(r.out.end(), buf.begin(), buf.begin() + frame);
  }
  r.c = rec.counters();
  if (r.n_snr_rec) r.snr_recovered /= r.n_snr_rec;
  if (r.n_snr_plc) r.snr_concealed /= r.n_snr_plc;
  opus_decoder_destroy(dec);
  return r;
}

std::vector<bool> NoLoss(size_t n) { return std::vector<bool>(n, false); }

std::vector<bool> RandomLoss(size_t n, double p, uint64_t seed) {
  Rng rng(seed);
  std::vector<bool> d(n, false);
  for (size_t i = 1; i + 1 < n; ++i) d[i] = rng.Uniform() < p;
  return d;
}

std::vector<bool> Burst(size_t n, size_t start, size_t frames) {
  std::vector<bool> d(n, false);
  for (size_t i = start; i < start + frames && i + 1 < n; ++i) d[i] = true;
  return d;
}

const Stream& OnStream() {
  static const Stream s = [] {
    const auto sig = MakeSignal(12.0, 1);
    return Encode(sig, 100);
  }();
  return s;
}

const std::vector<int16_t>& RefDecode(int fs) {
  static std::vector<int16_t> r48, r16;
  std::vector<int16_t>& r = fs == kFs ? r48 : r16;
  if (r.empty()) r = DecodeAll(OnStream(), fs);
  return r;
}

void PrintRun(const char* name, const RunResult& r) {
  std::printf(
      "  %-14s lost=%d (recoverable %d) missing=%llu offered=%llu played=%d "
      "late=%llu superseded=%llu concealed=%d level_err_dred=%.1f level_err_plc=%.1f dB\n",
      name, r.lost, r.lost_recoverable,
      static_cast<unsigned long long>(r.c.missing_frames),
      static_cast<unsigned long long>(r.c.frames_offered), r.recovered,
      static_cast<unsigned long long>(r.c.frames_late),
      static_cast<unsigned long long>(r.c.frames_superseded), r.concealed,
      r.snr_recovered, r.snr_concealed);
}

// -------------------------------------------------------------------------

void TestEncoderWireShape() {
  std::printf("encoder wire shape\n");
  const Stream& on = OnStream();
  OpusDredProbe probe;
  int with = 0;
  long bytes = 0;
  for (size_t i = 0; i < on.packets.size(); ++i) {
    CHECK(static_cast<int>(on.packets[i].size()) == kPacketBytes);
    const int b = probe.RedundancyBytes(on.packets[i].data(),
                                        on.packets[i].size());
    if (i >= 5 && b > 0) {
      ++with;
      bytes += b;
    }
  }
  const int counted = static_cast<int>(on.packets.size()) - 5;
  std::printf("  packets with redundancy %d of %d, mean padding %.1f bytes\n",
              with, counted, with ? static_cast<double>(bytes) / with : 0.0);
  CHECK_RANGE(static_cast<double>(with) / counted, 0.9, 1.0);
  CHECK_RANGE(with ? static_cast<double>(bytes) / with : 0.0, 20, 120);

  const auto sig = MakeSignal(3.0, 1);
  const Stream off = Encode(sig, 0);
  int off_with = 0;
  for (const auto& p : off.packets) {
    CHECK(static_cast<int>(p.size()) == kPacketBytes);
    if (probe.RedundancyBytes(p.data(), p.size()) > 0) ++off_with;
  }
  CHECK(off_with == 0);
}

void TestNoLossUntouched() {
  std::printf("no loss: no work, output equals a plain decode\n");
  const Stream& s = OnStream();
  RunResult r = RunChannel(s, NoLoss(s.packets.size()), kFs, 1000, nullptr);
  CHECK(r.c.gaps == 0);
  CHECK(r.c.carriers == 0);
  CHECK(r.c.frames_offered == 0);
  const auto& ref = RefDecode(kFs);
  CHECK(r.out.size() == ref.size());
  CHECK(r.out == ref);
}

void TestRandom(double p, uint64_t seed, int fs, double min_ratio) {
  std::printf("random loss %.0f %%, decoder %d Hz\n", p * 100, fs);
  const Stream& s = OnStream();
  const auto& ref = RefDecode(fs);
  RunResult r = RunChannel(s, RandomLoss(s.packets.size(), p, seed), fs,
                           0xFFFFF000u, &ref);
  PrintRun("random", r);
  CHECK(r.lost > 10);
  CHECK(static_cast<int>(r.c.missing_frames) == r.lost_recoverable);
  CHECK(r.recovered + r.concealed == r.lost_recoverable);
  CHECK(static_cast<double>(r.recovered) / r.lost_recoverable >= min_ratio);
  CHECK(r.c.frames_played == static_cast<uint64_t>(r.recovered));
  // Every offered frame was played here (the receiver has no delay).
  CHECK(r.c.frames_offered == r.c.frames_played);
  CHECK(r.c.frames_late == 0 && r.c.errors == 0);
  // The recovered frames have about the level of the lost ones.
  CHECK(r.n_snr_rec == 0 || r.snr_recovered < 6.0);
}

// The frames that can be recovered after a burst: the lost frame j (oldest
// first, of `frames`) lies (frames - j) * kFrame samples before the packet
// that ends the burst, and the redundancy reaches back exactly as far as a
// full parse of that packet says, measured separately from the recovery.
int ExpectedRecovered(const Stream& s, size_t carrier, size_t frames) {
  OpusDredProbe probe;
  const int reach = probe.ReachSamples(s.packets[carrier].data(),
                                       s.packets[carrier].size(), kFs);
  CHECK(reach >= 0);
  int n = 0;
  for (size_t j = 0; j < frames; ++j) {
    if (static_cast<int64_t>(frames - j) * kFrame <= reach) ++n;
  }
  return std::min<int>(n, static_cast<int>(kRecoveredFramesMaxPerPacket));
}

void TestBurst(int ms, double min_fraction) {
  std::printf("burst %d ms at 9 positions\n", ms);
  const Stream& s = OnStream();
  const auto& ref = RefDecode(kFs);
  const size_t frames = static_cast<size_t>(ms / 60);
  double sum = 0;
  int count = 0, worst = 1 << 30;
  double err_rec = 0, err_plc = 0;
  int n_rec = 0, n_plc = 0;
  for (size_t start = 20; start < 160; start += 16) {
    RunResult r = RunChannel(s, Burst(s.packets.size(), start, frames), kFs, 5,
                             &ref);
    CHECK(static_cast<size_t>(r.lost) == frames);
    CHECK(r.c.gaps == 1);
    CHECK(static_cast<size_t>(r.c.missing_frames) == frames);
    CHECK(r.c.frames_played == static_cast<uint64_t>(r.recovered));
    CHECK(r.recovered + r.concealed == static_cast<int>(frames));
    // What is offered is exactly the newest frames the redundancy reaches.
    CHECK(r.c.frames_offered == static_cast<uint64_t>(r.recovered));
    // The exact assertion: what comes back is what the carrier reaches.
    CHECK(r.recovered == ExpectedRecovered(s, start + frames, frames));
    sum += r.recovered;
    ++count;
    worst = std::min(worst, r.recovered);
    err_rec += r.snr_recovered * r.n_snr_rec;
    n_rec += r.n_snr_rec;
    err_plc += r.snr_concealed * r.n_snr_plc;
    n_plc += r.n_snr_plc;
  }
  const double mean = sum / count;
  std::printf(
      "  %d of %zu frames recovered on average, worst position %d; level "
      "error %.1f dB (recovered) %.1f dB (concealed)\n",
      static_cast<int>(mean + 0.5), frames, worst, n_rec ? err_rec / n_rec : 0.0,
      n_plc ? err_plc / n_plc : 0.0);
  // Only a loose quality check, on top of the exact one above: the encoder
  // spends the redundancy where the signal needs it, so how far it reaches
  // depends on the signal and, a little, on the CPU. On average more than
  // `min_fraction` of the burst must come back on this stream.
  CHECK(mean >= min_fraction * static_cast<double>(frames));
}

// What the jitter buffer does with the recovered frames of one packet: a model
// of the packet buffer (a full buffer is flushed by the next insertion, real
// packets included), with the insertion rule that NetEq applies.
struct BufferModel {
  size_t cap;
  size_t size = 0;
  bool flushed = false;
  explicit BufferModel(size_t c) : cap(c) {}
  void Insert() {
    if (size >= cap) {
      size = 0;
      flushed = true;
    }
    ++size;
  }
  size_t Free() const { return cap > size ? cap - size : 0; }
};

void TestInsertionPlan() {
  std::printf("recovered frames never flush the packet buffer\n");
  CHECK(RecoveredFramesToKeep(16, 15, 2, 16) == 13);
  CHECK(RecoveredFramesToKeep(16, 2, 2, 16) == 0);
  CHECK(RecoveredFramesToKeep(16, 0, 2, 16) == 0);
  CHECK(RecoveredFramesToKeep(3, 15, 2, 16) == 3);
  CHECK(RecoveredFramesToKeep(400, 100, 2, 16) == 16);
  CHECK(RecoveredFramesToKeep(0, 15, 2, 16) == 0);
  const size_t kCap = 17;  // the limit the apps set
  // An outage of one second with 60 ms packets (16 frames to recover) while
  // one packet is still buffered: the case the feature exists for.
  {
    BufferModel before_fix(kCap);
    before_fix.Insert();                                   // buffered packet
    before_fix.Insert();                                   // the real packet
    for (int i = 0; i < 16; ++i) before_fix.Insert();      // all 16 frames
    CHECK(before_fix.flushed);  // inserting everything loses the real packet
    BufferModel m(kCap);
    m.Insert();
    m.Insert();
    const size_t keep =
        RecoveredFramesToKeep(16, m.Free(), kRecoveredFramesReserveSlots,
                             kRecoveredFramesMaxPerPacket);
    for (size_t i = 0; i < keep; ++i) m.Insert();
    CHECK(!m.flushed);
    CHECK(m.size == 2 + keep);
    CHECK(m.Free() >= kRecoveredFramesReserveSlots);
  }
  // Any buffer fill, any number of playable frames (2.5 ms packets make 400).
  for (size_t buffered = 0; buffered < kCap; ++buffered) {
    for (size_t candidates = 0; candidates <= 400; candidates += 7) {
      BufferModel m(kCap);
      for (size_t i = 0; i < buffered; ++i) m.Insert();
      m.Insert();  // the real packet of the carrier
      const size_t keep =
          RecoveredFramesToKeep(candidates, m.Free(), kRecoveredFramesReserveSlots,
                               kRecoveredFramesMaxPerPacket);
      CHECK(keep <= kRecoveredFramesMaxPerPacket);
      for (size_t i = 0; i < keep; ++i) m.Insert();
      CHECK(!m.flushed);
    }
  }
}

// The packet buffer as PacketBuffer::InsertPacket treats it, with the same
// eviction rule (EvictOldestRecoveredFrame is the code the buffer uses).
struct Slot {
  uint32_t ts;
  int level;  // 0 real, 1 in-band FEC, 2 recovered
};
struct FullModel {
  size_t cap;
  std::list<Slot> buf;
  int flushes = 0;
  int evicted = 0;
  explicit FullModel(size_t c) : cap(c) {}
  size_t Free() const { return cap > buf.size() ? cap - buf.size() : 0; }
  void Insert(Slot s) {
    if (buf.size() >= cap) {
      if (s.level >= 2) return;  // dropped, never evicts, never flushes
      if (EvictOldestRecoveredFrame(buf, [](const Slot& x) { return x.level; })) {
        ++evicted;
      } else {
        buf.clear();
        ++flushes;
      }
    }
    auto it = buf.begin();  // ordered by time, like the real buffer
    while (it != buf.end() && it->ts < s.ts) ++it;
    buf.insert(it, s);
  }
  void Pull() {  // playout takes the oldest
    if (!buf.empty()) buf.pop_front();
  }
  std::vector<uint32_t> Real() const {
    std::vector<uint32_t> v;
    for (const Slot& x : buf) if (x.level < 2) v.push_back(x.ts);
    return v;
  }
  size_t Recovered() const {
    size_t n = 0;
    for (const Slot& x : buf) if (x.level >= 2) ++n;
    return n;
  }
};

void TestEvictionRule() {
  std::printf("real packets evict recovered frames before anything is flushed\n");
  // The case from the review: cap 17, 8 packets buffered, 6 lost, the carrier
  // goes in with 6 recovered frames (15 held), then 3 real packets arrive
  // before the next playout.
  {
    FullModel m(17);
    uint32_t ts = 0;
    for (int i = 0; i < 8; ++i) m.Insert({ts++, 0});
    ts += 6;  // six lost
    m.Insert({ts++, 0});  // the carrier
    const size_t keep = RecoveredFramesToKeep(
        6, m.Free(), webrtc::kRecoveredFramesReserveSlots,
        kRecoveredFramesMaxPerPacket);
    CHECK(keep == 6);
    for (size_t i = 0; i < keep; ++i) m.Insert({8 + static_cast<uint32_t>(i), 2});
    CHECK(m.buf.size() == 15);
    for (int i = 0; i < 3; ++i) m.Insert({ts++, 0});
    CHECK(m.flushes == 0);
    CHECK(m.evicted == 1);
    CHECK(m.buf.size() == 17);
    CHECK(m.Real().size() == 8 + 1 + 3);  // nothing real was lost
  }
  // Random sequences of real arrivals, losses, carriers and playout pulls:
  // a twin that never receives recovered frames flushes exactly when the
  // buffer with them does (never earlier, never later), and holds the same
  // real packets at all times.
  Rng rng(2027);
  for (int run = 0; run < 400; ++run) {
    const size_t cap = 3 + rng.Next() % 20;
    FullModel m(cap), twin(cap);
    uint32_t ts = 0;
    for (int step = 0; step < 300; ++step) {
      const uint32_t what = rng.Next() % 10;
      if (what < 5) {  // a real packet
        m.Insert({ts, 0});
        twin.Insert({ts, 0});
        ++ts;
      } else if (what < 7) {  // playout pulls one: a real packet leaves both
        const bool front_is_recovered = !m.buf.empty() && m.buf.front().level >= 2;
        m.Pull();
        if (!front_is_recovered) twin.Pull();
      } else {  // a loss and then a carrier
        const uint32_t lost = 1 + rng.Next() % 20;
        const uint32_t first_lost = ts;
        ts += lost;
        m.Insert({ts, 0});
        twin.Insert({ts, 0});
        ++ts;
        const size_t playable = rng.Next() % (lost + 1);
        const size_t keep = RecoveredFramesToKeep(
            playable, m.Free(), webrtc::kRecoveredFramesReserveSlots,
            kRecoveredFramesMaxPerPacket);
        for (size_t i = 0; i < keep; ++i) {
          m.Insert({first_lost + static_cast<uint32_t>(lost - keep + i), 2});
        }
      }
      CHECK(m.flushes == twin.flushes);
      CHECK(m.Real() == twin.Real());
    }
  }
}

void TestStaleState() {
  std::printf("stale position: switch off and on, backward jump, reorder\n");
  const Stream& s = OnStream();
  OpusDecoder* dec = NewDecoder(kFs);
  std::vector<int16_t> buf(kFrame);
  // Switch off and on again: the engine resets the core while it is off, so
  // the first packet afterwards is the start of a stream, not a gap.
  {
    OpusDredRecovery rec(kFs);
    for (uint32_t i = 0; i < 20; ++i) {
      rec.OnPacket(s.packets[i].data(), s.packets[i].size(), 5 + i * kFrame,
                   kFrame);
    }
    rec.Reset();  // receive switch turned off
    auto res = rec.OnPacket(s.packets[60].data(), s.packets[60].size(),
                            5 + 60 * kFrame, kFrame);
    CHECK(res.frames.empty() && res.missing_frames == 0);
    CHECK(rec.counters().gaps == 0);
  }
  // A timestamp base that jumps backward by far more than a second: the
  // packet starts a new stream (no recovery for it), and recovery works again
  // from the packets after it.
  {
    OpusDredRecovery rec(kFs);
    uint32_t ts = 1000000;
    for (int i = 0; i < 30; ++i, ts += kFrame) {
      rec.OnPacket(s.packets[i].data(), s.packets[i].size(), ts, kFrame);
    }
    const uint32_t base = ts - 12 * kFs;  // twelve seconds back
    auto res = rec.OnPacket(s.packets[30].data(), s.packets[30].size(), base,
                            kFrame);
    CHECK(res.frames.empty() && res.missing_frames == 0);
    CHECK(rec.counters().gaps == 0);
    // Packet 31 is lost, 32 arrives: one frame is missing and comes back as far
    // as the carrier reaches.
    res = rec.OnPacket(s.packets[32].data(), s.packets[32].size(),
                       base + 2 * kFrame, kFrame);
    CHECK(rec.counters().gaps == 1);
    CHECK(res.missing_frames == 1);
    CHECK(static_cast<int>(res.frames.size()) == ExpectedRecovered(s, 32, 1));
    for (auto& f : res.frames) rec.OnFrameDestroyed(f.fate);
  }
  // A forward jump of more than ten seconds restarts too, without a gap.
  {
    OpusDredRecovery rec(kFs);
    rec.OnPacket(s.packets[0].data(), s.packets[0].size(), 0, kFrame);
    auto res = rec.OnPacket(s.packets[1].data(), s.packets[1].size(),
                            20u * kFs, kFrame);
    CHECK(res.frames.empty() && rec.counters().gaps == 0);
    res = rec.OnPacket(s.packets[3].data(), s.packets[3].size(),
                       20u * kFs + 2 * kFrame, kFrame);
    CHECK(rec.counters().gaps == 1);
    for (auto& f : res.frames) rec.OnFrameDestroyed(f.fate);
  }
  // A packet that arrives late by a few frames is a reorder, not a restart:
  // the position stays, and the packet after the newest is no gap.
  {
    OpusDredRecovery rec(kFs);
    uint32_t t = 7;
    rec.OnPacket(s.packets[0].data(), s.packets[0].size(), t, kFrame);
    rec.OnPacket(s.packets[2].data(), s.packets[2].size(), t + 2 * kFrame,
                 kFrame);
    const uint64_t gaps = rec.counters().gaps;
    rec.OnPacket(s.packets[1].data(), s.packets[1].size(), t + kFrame, kFrame);
    rec.OnPacket(s.packets[3].data(), s.packets[3].size(), t + 3 * kFrame,
                 kFrame);
    CHECK(rec.counters().gaps == gaps);
  }
  opus_decoder_destroy(dec);
}

// Hostile input through the entry points the engine uses: the packet time
// comes from the library (as PacketDuration does), then OnPacket, then the
// decode of whatever was offered.
void TestHostileInput() {
  std::printf("hostile packets: random bytes, truncated and rewritten tails\n");
  const Stream& s = OnStream();
  Rng rng(99);
  OpusDecoder* dec = NewDecoder(kFs);
  OpusDredRecovery rec(kFs);
  OpusDredProbe probe;
  std::vector<int16_t> buf(5760);
  uint32_t ts = 0;
  long offered = 0, tried = 0;
  auto feed = [&](const std::vector<uint8_t>& p) {
    if (p.empty()) return;
    const int dur = opus_packet_get_nb_samples(p.data(),
                                               static_cast<opus_int32>(p.size()),
                                               kFs);
    probe.RedundancyBytes(p.data(), p.size());
    probe.ReachSamples(p.data(), p.size(), kFs);
    if (dur <= 0) return;
    ++tried;
    ts += static_cast<uint32_t>(dur) * (1 + rng.Next() % 3);
    auto res = rec.OnPacket(p.data(), p.size(), ts, dur);
    for (auto& f : res.frames) {
      ++offered;
      rec.Decode(dec, res.parsed.get(), f.fate, f.offset_samples, buf.data(),
                 dur);
      rec.OnFrameDestroyed(f.fate);
    }
  };
  // Fully random payloads, a third of them with a TOC byte that asks for the
  // padding (code 3 frame count byte with the padding flag).
  for (int it = 0; it < 20000; ++it) {
    std::vector<uint8_t> p(1 + rng.Next() % 400);
    for (auto& b : p) b = static_cast<uint8_t>(rng.Next());
    if (it % 3 == 0 && p.size() > 3) {
      p[0] = static_cast<uint8_t>((p[0] & 0xfc) | 3);
      p[1] = static_cast<uint8_t>(0x40 | (p[1] & 0x3f));  // padding flag
    }
    feed(p);
  }
  // Every truncation of the tail of valid packets (cuts inside the extension
  // header and its payload), and tails rewritten with random bytes.
  for (int k = 0; k < 40; ++k) {
    const std::vector<uint8_t>& valid = s.packets[20 + k];
    for (size_t cut = 1; cut <= valid.size(); ++cut) {
      feed(std::vector<uint8_t>(valid.begin(), valid.begin() + cut));
    }
    for (int r = 0; r < 200; ++r) {
      std::vector<uint8_t> p = valid;
      const size_t from = p.size() > 120 ? p.size() - 120 : 1;
      const size_t n = 1 + rng.Next() % 8;
      for (size_t i = 0; i < n; ++i) {
        p[from + rng.Next() % (p.size() - from)] = static_cast<uint8_t>(rng.Next());
      }
      feed(p);
    }
  }
  std::printf("  %ld packets parsed, %ld frames offered and decoded, errors=%llu\n",
              tried, offered,
              static_cast<unsigned long long>(rec.counters().errors));
  CHECK(tried > 1000);
  opus_decoder_destroy(dec);
}

void TestOutage() {
  std::printf("outage 3 s (50 frames)\n");
  const Stream& s = OnStream();
  RunResult r = RunChannel(s, Burst(s.packets.size(), 60, 50), kFs, 5,
                           nullptr);
  PrintRun("outage", r);
  CHECK(r.c.missing_frames == 50);
  CHECK(r.recovered >= 6 && r.recovered <= 17);
  // The frames are the newest ones: the concealed ones come first.
  CHECK(r.recovered + r.concealed == 50);
}

void TestUnknownVersion() {
  std::printf("unknown redundancy version falls back to concealment\n");
  const Stream& s = OnStream();
  int changed = 0;
  Stream bad = s;
  for (auto& p : bad.packets) {
    // The extension sits in the padding at the end of the packet: take the
    // last occurrence, not a chance match inside the coded audio.
    for (size_t k = p.size() - 1; k-- > 0;) {
      if (p[k] == 'D' && p[k + 1] == webrtc::kOpusDredFormatVersion) {
        p[k + 1] = webrtc::kOpusDredFormatVersion + 1;
        ++changed;
        break;
      }
    }
  }
  std::printf("  packets with the version byte changed: %d\n", changed);
  CHECK(changed > 190);
  std::vector<bool> drop = Burst(bad.packets.size(), 40, 3);
  RunResult r = RunChannel(bad, drop, kFs, 77, nullptr);
  PrintRun("version+1", r);
  CHECK(r.c.gaps == 1 && r.c.carriers == 0 && r.recovered == 0);
  CHECK(r.concealed == 3 && r.c.errors == 0);
  // The changed stream still decodes normally.
  CHECK(DecodeAll(bad, kFs) == RefDecode(kFs));
}

void TestGapNotWholeFrames() {
  std::printf("gap that is not a whole number of frames: concealment\n");
  const Stream& s = OnStream();
  OpusDredRecovery rec(kFs);
  auto r0 = rec.OnPacket(s.packets[0].data(), s.packets[0].size(), 0, kFrame);
  CHECK(r0.frames.empty());
  auto r1 = rec.OnPacket(s.packets[1].data(), s.packets[1].size(),
                         kFrame + 1000, kFrame);
  CHECK(r1.frames.empty() && r1.missing_frames == 0);
  CHECK(rec.counters().gaps == 1 && rec.counters().carriers == 0);
}

void TestWrap() {
  std::printf("timestamp wrap-around\n");
  const Stream& s = OnStream();
  const auto& ref = RefDecode(kFs);
  // The stream crosses 2^32 after 40 frames.
  const uint32_t first = 0u - 40u * kFrame;
  RunResult r = RunChannel(s, Burst(s.packets.size(), 38, 4), kFs, first,
                           &ref);
  PrintRun("wrap", r);
  CHECK(r.recovered == 4 && r.c.frames_played == 4);
}

void TestReorderAndLate() {
  std::printf("reordered packet supersedes, undecoded frame counts as late\n");
  const Stream& s = OnStream();
  {
    OpusDredRecovery rec(kFs);
    rec.OnPacket(s.packets[0].data(), s.packets[0].size(), 0, kFrame);
    rec.OnPacket(s.packets[1].data(), s.packets[1].size(), kFrame, kFrame);
    // Packet 2 is late: 3 arrives first.
    auto r3 = rec.OnPacket(s.packets[3].data(), s.packets[3].size(),
                           3 * kFrame, kFrame);
    CHECK(r3.frames.size() == 1 && r3.frames[0].timestamp == 2u * kFrame);
    CHECK(r3.frames[0].offset_samples == kFrame);
    // Now packet 2 itself arrives.
    auto r2 = rec.OnPacket(s.packets[2].data(), s.packets[2].size(),
                           2 * kFrame, kFrame);
    CHECK(r2.frames.empty() && r2.missing_frames == 0);
    CHECK(rec.counters().frames_superseded == 1);
    rec.OnFrameDestroyed(r3.frames[0].fate);
    CHECK(rec.counters().frames_late == 0);
    // A later packet is not a gap any more.
    auto r4 = rec.OnPacket(s.packets[4].data(), s.packets[4].size(),
                           4 * kFrame, kFrame);
    CHECK(r4.missing_frames == 0);
  }
  {
    OpusDredRecovery rec(kFs);
    rec.OnPacket(s.packets[0].data(), s.packets[0].size(), 0, kFrame);
    auto r2 = rec.OnPacket(s.packets[2].data(), s.packets[2].size(),
                           2 * kFrame, kFrame);
    CHECK(r2.frames.size() == 1);
    rec.OnFrameDestroyed(r2.frames[0].fate);  // dropped undecoded
    CHECK(rec.counters().frames_late == 1 && rec.counters().frames_played == 0);
    // An in-band FEC frame for another time does not touch it.
    rec.NoteCovered(12345);
    CHECK(rec.counters().frames_superseded == 0);
  }
  {
    // A duplicate of the newest packet is not a gap.
    OpusDredRecovery rec(kFs);
    rec.OnPacket(s.packets[0].data(), s.packets[0].size(), 0, kFrame);
    auto d = rec.OnPacket(s.packets[0].data(), s.packets[0].size(), 0, kFrame);
    CHECK(d.missing_frames == 0 && rec.counters().gaps == 0);
    rec.Reset();
    rec.OnPacket(s.packets[5].data(), s.packets[5].size(), 99999, kFrame);
    CHECK(rec.counters().gaps == 0);
  }
}

void TestFuzz() {
  std::printf("damaged packets never crash\n");
  const Stream& s = OnStream();
  Rng rng(7);
  OpusDecoder* dec = NewDecoder(kFs);
  OpusDredRecovery rec(kFs);
  std::vector<int16_t> buf(kFrame);
  uint32_t ts = 0;
  int frames = 0;
  for (int it = 0; it < 6000; ++it) {
    std::vector<uint8_t> p = s.packets[20 + (rng.Next() % 150)];
    const int kind = rng.Next() % 4;
    if (kind == 0) {
      p[rng.Next() % p.size()] ^= static_cast<uint8_t>(1u << (rng.Next() % 8));
    } else if (kind == 1) {
      p.resize(1 + rng.Next() % p.size());
    } else if (kind == 2) {
      for (int k = 0; k < 6; ++k) p[rng.Next() % p.size()] = rng.Next();
    }  // kind 3: intact
    ts += kFrame * (2 + rng.Next() % 3);  // always a gap of 1..3 frames
    auto res = rec.OnPacket(p.data(), p.size(), ts, kFrame);
    for (auto& f : res.frames) {
      const int n = rec.Decode(dec, res.parsed.get(), f.fate, f.offset_samples,
                               buf.data(), kFrame);
      (void)n;
      ++frames;
      rec.OnFrameDestroyed(f.fate);
    }
    opus_decode(dec, p.data(), static_cast<opus_int32>(p.size()), buf.data(),
                kFrame, 0);
  }
  std::printf("  6000 damaged packets, %d frames decoded, errors=%llu\n",
              frames, static_cast<unsigned long long>(rec.counters().errors));
  CHECK(true);
  opus_decoder_destroy(dec);
}

void TestCost() {
  std::printf("cost: clean packets, gap parse, recovered frame\n");
  const Stream& s = OnStream();
  using Clock = std::chrono::steady_clock;
  OpusDredRecovery rec(kFs);
  const int kN = 100000;
  auto t0 = Clock::now();
  for (int i = 0; i < kN; ++i) {
    rec.OnPacket(s.packets[i % 100].data(), s.packets[i % 100].size(),
                 static_cast<uint32_t>(i) * kFrame, kFrame);
  }
  const double clean_ns =
      std::chrono::duration<double, std::nano>(Clock::now() - t0).count() / kN;
  CHECK(rec.counters().gaps == 0);
  // Gap packets: parse only.
  OpusDredRecovery rec2(kFs);
  OpusDecoder* dec = NewDecoder(kFs);
  std::vector<int16_t> buf(kFrame);
  // Warm the decoder with a few packets.
  for (int i = 0; i < 10; ++i) {
    opus_decode(dec, s.packets[i].data(),
                static_cast<opus_int32>(s.packets[i].size()), buf.data(),
                kFrame, 0);
  }
  rec2.OnPacket(s.packets[9].data(), s.packets[9].size(), 0, kFrame);
  double parse_us = 0, dec_us = 0, plc_us = 0, dec_norm_us = 0;
  int n = 0, nd = 0;
  uint32_t ts = kFrame;
  for (int i = 10; i < 150; ++i) {
    ts += 2 * kFrame;  // one frame missing before each packet
    auto a = Clock::now();
    auto res = rec2.OnPacket(s.packets[i].data(), s.packets[i].size(), ts,
                             kFrame);
    auto b = Clock::now();
    parse_us += std::chrono::duration<double, std::micro>(b - a).count();
    ++n;
    for (auto& f : res.frames) {
      auto c = Clock::now();
      rec2.Decode(dec, res.parsed.get(), f.fate, f.offset_samples, buf.data(),
                  kFrame);
      auto d = Clock::now();
      dec_us += std::chrono::duration<double, std::micro>(d - c).count();
      ++nd;
      rec2.OnFrameDestroyed(f.fate);
    }
    auto e = Clock::now();
    opus_decode(dec, s.packets[i].data(),
                static_cast<opus_int32>(s.packets[i].size()), buf.data(),
                kFrame, 0);
    dec_norm_us +=
        std::chrono::duration<double, std::micro>(Clock::now() - e).count();
    auto g = Clock::now();
    opus_decode(dec, nullptr, 0, buf.data(), kFrame, 0);
    plc_us += std::chrono::duration<double, std::micro>(Clock::now() - g).count();
  }
  std::printf(
      "  clean packet %.0f ns; gap parse %.0f us; recovered frame (first in "
      "packet incl. neural pass) %.0f us; normal decode %.0f us; concealed "
      "frame %.0f us (host x86-64, not a phone)\n",
      clean_ns, parse_us / n, nd ? dec_us / nd : 0.0, dec_norm_us / n,
      plc_us / n);
  opus_decoder_destroy(dec);
}

void Dump(const std::string& dir) {
  const auto sig = MakeSignal(12.0, 1);
  const Stream on = Encode(sig, 100);
  const Stream off = Encode(sig, 0);
  auto wr = [&](const std::string& name, const void* p, size_t n) {
    FILE* f = std::fopen((dir + "/" + name).c_str(), "wb");
    if (!f) std::exit(2);
    std::fwrite(p, 1, n, f);
    std::fclose(f);
  };
  auto wpk = [&](const std::string& name, const Stream& s) {
    FILE* f = std::fopen((dir + "/" + name).c_str(), "wb");
    for (const auto& p : s.packets) {
      const uint32_t n = static_cast<uint32_t>(p.size());
      std::fwrite(&n, 4, 1, f);
      std::fwrite(p.data(), 1, p.size(), f);
    }
    std::fclose(f);
  };
  wr("signal.pcm", sig.data(), sig.size() * 2);
  wpk("packets_on.bin", on);
  wpk("packets_off.bin", off);
  const auto don = DecodeAll(on, kFs);
  const auto doff = DecodeAll(off, kFs);
  wr("dec_on.pcm", don.data(), don.size() * 2);
  wr("dec_off.pcm", doff.data(), doff.size() * 2);
}

}  // namespace

int main(int argc, char** argv) {
  std::printf("libopus %s, DRED compiled in: %d\n", opus_get_version_string(),
              webrtc::OpusDredCompiledIn() ? 1 : 0);
  if (!webrtc::OpusDredCompiledIn()) {
    std::printf("FAIL: library has no DRED\n");
    return 1;
  }
  if (argc >= 3 && std::string(argv[1]) == "dump") {
    Dump(argv[2]);
    return 0;
  }
  TestEncoderWireShape();
  TestNoLossUntouched();
  TestRandom(0.10, 11, kFs, 0.95);
  TestRandom(0.10, 12, kFs, 0.95);
  TestRandom(0.20, 13, kFs, 0.90);
  TestRandom(0.10, 14, 16000, 0.95);
  // Coverage depends on what the redundancy had room for at that point of the
  // signal (and on the CPU the encoder ran on, which changes the rate split
  // slightly), so the bounds are on the mean over positions and are loose on
  // the worst one.
  TestBurst(120, 0.8);
  TestBurst(240, 0.7);
  TestBurst(480, 0.6);
  TestBurst(960, 0.4);
  TestOutage();
  TestInsertionPlan();
  TestEvictionRule();
  TestStaleState();
  TestHostileInput();
  TestUnknownVersion();
  TestGapNotWholeFrames();
  TestWrap();
  TestReorderAndLate();
  TestFuzz();
  TestCost();
  std::printf("%d checks, %d failed\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
