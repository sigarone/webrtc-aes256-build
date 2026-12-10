// Q-Audion Opus band-limit tests (T12). Spliced into
// modules/audio_coding/codecs/opus/audio_encoder_opus_unittest.cc, inside
// namespace webrtc, by m150/ci/apply-tests.py (the tests are not part of the
// shipped patch series). They use the helpers of that file's anonymous
// namespace (kInitialTimeUs, kDefaultOpusPayloadType) and the includes
// apply-tests.py adds (<cmath>, rtc_base/qaudion_tuning.h).
//
// What they pin (patch P13): with the app's wire policy (mono, 60 ms, 32 kbps
// CBR, in-band FEC on, DTX off) a cap on the coded band makes the real encoder
// emit narrowband packets, lifting the cap lets it leave narrowband again, the
// SDP maxplaybackrate stays a hard ceiling, and through all of it every packet
// has the same size (CBR). The tuning state is process-wide, so each test
// restores it.
//
// libopus does not jump to a new band mid-call: its SILK layer changes its
// internal sample rate one step at a time (wideband, mediumband, narrowband)
// and only on frames without speech, which takes seconds, in both directions.
// So the tests either set the cap before the encoder exists (narrowband from
// the first packets) or give it up to 300 packets (18 s) for a change in the
// middle of a call, and the test signal has the pauses of real speech.
//
// Packet bands are read from the Opus TOC byte (RFC 6716 section 3.1): the
// config number is toc >> 3; 0..3 SILK narrowband, 4..7 SILK mediumband,
// 8..11 SILK wideband, 12..13 hybrid super-wideband, 14..15 hybrid fullband,
// 16..19 CELT narrowband, 20..23 CELT wideband, 24..27 CELT super-wideband,
// 28..31 CELT fullband.

class QaudionOpusBandLimit : public ::testing::Test {
 protected:
  static constexpr int kPacketMs = 60;
  static constexpr int kBitrateBps = 32000;
  // 32 kbps for 60 ms, in bytes: what a CBR packet must always be.
  static constexpr size_t kCbrPacketBytes = kBitrateBps / 8 * kPacketMs / 1000;

  QaudionOpusBandLimit() : saved_max_rate_(qaudion::OpusEncoderMaxPlaybackRate()) {
    qaudion::SetOpusEncoderMaxPlaybackRate(-1);
  }
  ~QaudionOpusBandLimit() override {
    qaudion::SetOpusEncoderMaxPlaybackRate(saved_max_rate_);
  }

  std::unique_ptr<AudioEncoderOpusImpl> MakeWireEncoder(int sdp_max_rate_hz) {
    AudioEncoderOpusConfig config;
    config.frame_size_ms = kPacketMs;
    config.sample_rate_hz = 48000;
    config.num_channels = 1;
    config.application = AudioEncoderOpusConfig::ApplicationMode::kVoip;
    config.bitrate_bps = kBitrateBps;
    config.cbr_enabled = true;
    config.fec_enabled = true;
    config.dtx_enabled = false;
    config.max_playback_rate_hz = sdp_max_rate_hz;
    config.supported_frame_lengths_ms.push_back(kPacketMs);
    return std::make_unique<AudioEncoderOpusImpl>(
        CreateTestEnvironment({.time = &time_controller_}), std::move(config),
        kDefaultOpusPayloadType);
  }

  // A voiced-speech-like test signal below 3.2 kHz (harmonics of a gliding
  // 120..170 Hz pitch, slow syllable-like level changes, a pause of 300 ms in
  // every 1.2 s, a little noise), 10 ms at a time, deterministic.
  std::vector<int16_t> NextBlock10ms() {
    constexpr int kSamples = 480;
    constexpr double kTwoPi = 6.283185307179586;
    std::vector<int16_t> block(kSamples);
    for (int i = 0; i < kSamples; ++i) {
      const double t = static_cast<double>(sample_pos_) / 48000.0;
      const double f0 = 145.0 + 25.0 * std::sin(kTwoPi * 0.7 * t);
      phase_ += kTwoPi * f0 / 48000.0;
      double s = 0;
      for (int h = 1; h <= 20; ++h) {
        s += std::sin(h * phase_) / h;
      }
      double level =
          0.5 + 0.5 * std::sin(kTwoPi * 3.0 * t);  // 3 syllables per second
      if (std::fmod(t, 1.2) > 0.9) {
        level = 0;  // the pause: only the noise below is left
      }
      noise_state_ = noise_state_ * 1664525u + 1013904223u;
      const double noise =
          (static_cast<double>(noise_state_ >> 16) / 65536.0 - 0.5) * 0.02;
      block[i] = static_cast<int16_t>(
          std::lround(6000.0 * level * s + 32768.0 * noise));
      ++sample_pos_;
    }
    return block;
  }

  struct Packet {
    size_t bytes;
    int toc_config;
  };

  // Feeds 10 ms blocks until `count` packets came out; returns them.
  std::vector<Packet> EncodePackets(AudioEncoderOpusImpl& encoder, int count) {
    std::vector<Packet> packets;
    Buffer encoded;
    while (static_cast<int>(packets.size()) < count) {
      for (int block = 0; block < kPacketMs / 10; ++block) {
        const std::vector<int16_t> audio = NextBlock10ms();
        encoded.Clear();
        const AudioEncoder::EncodedInfo info = encoder.Encode(
            rtp_timestamp_, std::span<const int16_t>(audio), &encoded);
        rtp_timestamp_ += audio.size();
        if (info.encoded_bytes > 0) {
          packets.push_back(
              {info.encoded_bytes, static_cast<int>(encoded.data()[0] >> 3)});
        }
      }
    }
    return packets;
  }

  // 0 narrowband, 1 mediumband, 2 wideband, 3 super-wideband, 4 fullband.
  static int BandOf(int toc_config) {
    if (toc_config < 12) {
      return toc_config / 4;
    }
    if (toc_config < 16) {
      return toc_config < 14 ? 3 : 4;
    }
    constexpr int kCelt[4] = {0, 2, 3, 4};
    return kCelt[(toc_config - 16) / 4];
  }

  GlobalSimulatedTimeController time_controller_{
      Timestamp::Micros(kInitialTimeUs)};

 private:
  const int saved_max_rate_;
  uint32_t rtp_timestamp_ = 0;
  uint32_t sample_pos_ = 0;
  uint32_t noise_state_ = 12345;
  double phase_ = 0;
};

TEST_F(QaudionOpusBandLimit, ACapSetBeforeTheCallIsNarrowbandFromTheStart) {
  qaudion::SetOpusEncoderMaxPlaybackRate(8000);
  auto encoder = MakeWireEncoder(/*sdp_max_rate_hz=*/48000);
  const std::vector<Packet> packets = EncodePackets(*encoder, 30);
  for (size_t i = 0; i < packets.size(); ++i) {
    EXPECT_EQ(packets[i].bytes, kCbrPacketBytes);
    EXPECT_EQ(BandOf(packets[i].toc_config), 0)
        << "packet " << i << " toc config " << packets[i].toc_config;
  }
}

TEST_F(QaudionOpusBandLimit, AWidebandCapNeverCodesAboveWideband) {
  qaudion::SetOpusEncoderMaxPlaybackRate(16000);
  auto encoder = MakeWireEncoder(/*sdp_max_rate_hz=*/48000);
  const std::vector<Packet> packets = EncodePackets(*encoder, 30);
  for (size_t i = 0; i < packets.size(); ++i) {
    EXPECT_EQ(packets[i].bytes, kCbrPacketBytes);
    EXPECT_LE(BandOf(packets[i].toc_config), 2)
        << "packet " << i << " toc config " << packets[i].toc_config;
  }
}

TEST_F(QaudionOpusBandLimit, TheSdpLimitStaysAHardCeiling) {
  // The remote asked for narrowband (maxplaybackrate=8000): an app limit that
  // is higher, or no limit at all, must not give it more than that.
  for (int app_limit_hz : {-1, 16000, 48000}) {
    qaudion::SetOpusEncoderMaxPlaybackRate(app_limit_hz);
    auto encoder = MakeWireEncoder(/*sdp_max_rate_hz=*/8000);
    const std::vector<Packet> packets = EncodePackets(*encoder, 20);
    for (size_t i = 0; i < packets.size(); ++i) {
      EXPECT_EQ(packets[i].bytes, kCbrPacketBytes);
      EXPECT_EQ(BandOf(packets[i].toc_config), 0)
          << "app limit " << app_limit_hz << " packet " << i;
    }
  }
}

TEST_F(QaudionOpusBandLimit, ACapInTheMiddleOfACallTakesHoldAndCanBeLifted) {
  auto encoder = MakeWireEncoder(/*sdp_max_rate_hz=*/48000);

  // No cap: at 32 kbps CBR libopus never picks narrowband on its own.
  for (const Packet& p : EncodePackets(*encoder, 20)) {
    EXPECT_EQ(p.bytes, kCbrPacketBytes);
    EXPECT_GE(BandOf(p.toc_config), 2) << "toc config " << p.toc_config;
  }

  // The app caps the band at 8 kHz (narrowband): within 18 s the packets are
  // narrowband, and not one of them changes size on the way.
  qaudion::SetOpusEncoderMaxPlaybackRate(8000);
  const std::vector<Packet> capped = EncodePackets(*encoder, 300);
  for (const Packet& p : capped) {
    EXPECT_EQ(p.bytes, kCbrPacketBytes);
  }
  for (size_t i = capped.size() - 20; i < capped.size(); ++i) {
    EXPECT_EQ(BandOf(capped[i].toc_config), 0)
        << "packet " << i << " toc config " << capped[i].toc_config;
  }

  // Lifting the cap lets the encoder leave narrowband again.
  qaudion::SetOpusEncoderMaxPlaybackRate(-1);
  const std::vector<Packet> lifted = EncodePackets(*encoder, 300);
  bool left_narrowband = false;
  for (const Packet& p : lifted) {
    EXPECT_EQ(p.bytes, kCbrPacketBytes);
    left_narrowband = left_narrowband || BandOf(p.toc_config) > 0;
  }
  EXPECT_TRUE(left_narrowband);
}

// ---------------------------------------------------------------------------
// T22 (P19, the loss-protection policy "sw3" through the real encoder).
//
// What they pin: with the policy on (the default) the packet loss hint the
// encoder gives libopus is 0 on a clean call and 3 once the reported loss is
// high, with the 2/4 % hysteresis; with it off the floor and the 20 %
// ceiling of P5 apply as before; a change of the switch in the middle of a
// call is picked up on the next frame; the number of hint changes is
// counted. The state the tests touch is process-wide: each test restores it.

class QaudionOpusLossPolicy : public ::testing::Test {
 protected:
  QaudionOpusLossPolicy()
      : saved_sw3_(qaudion::OpusLossPolicySw3()),
        saved_floor_(qaudion::OpusMinPacketLossPercent()) {
    qaudion::SetOpusMinPacketLossPercent(10);
  }
  ~QaudionOpusLossPolicy() override {
    qaudion::SetOpusLossPolicySw3(saved_sw3_);
    qaudion::SetOpusMinPacketLossPercent(saved_floor_);
  }

  std::unique_ptr<AudioEncoderOpusImpl> MakeWireEncoder() {
    AudioEncoderOpusConfig config;
    config.frame_size_ms = 60;
    config.sample_rate_hz = 48000;
    config.num_channels = 1;
    config.application = AudioEncoderOpusConfig::ApplicationMode::kVoip;
    config.bitrate_bps = 32000;
    config.cbr_enabled = true;
    config.fec_enabled = true;
    config.dtx_enabled = false;
    config.supported_frame_lengths_ms.push_back(60);
    return std::make_unique<AudioEncoderOpusImpl>(
        CreateTestEnvironment({.time = &time_controller_}), std::move(config),
        kDefaultOpusPayloadType);
  }

  // One 10 ms block of silence through Encode(): EncodeImpl() runs, which is
  // where a changed switch is picked up.
  void EncodeOneBlock(AudioEncoderOpusImpl& encoder) {
    const std::vector<int16_t> audio(480, 0);
    Buffer encoded;
    encoder.Encode(rtp_timestamp_, std::span<const int16_t>(audio), &encoded);
    rtp_timestamp_ += audio.size();
  }

  GlobalSimulatedTimeController time_controller_{
      Timestamp::Micros(kInitialTimeUs)};

 private:
  const bool saved_sw3_;
  const int saved_floor_;
  uint32_t rtp_timestamp_ = 0;
};

TEST_F(QaudionOpusLossPolicy, ACleanCallStartsAndStaysWithoutLossProtection) {
  qaudion::SetOpusLossPolicySw3(true);
  auto encoder = MakeWireEncoder();
  EXPECT_FLOAT_EQ(encoder->packet_loss_rate(), 0.0f);
  for (float loss : {0.0f, 0.0f, 0.005f, 0.01f, 0.039f, 0.0f}) {
    encoder->OnReceivedUplinkPacketLossFraction(loss);
    EXPECT_FLOAT_EQ(encoder->packet_loss_rate(), 0.0f) << loss;
  }
  EXPECT_EQ(encoder->qaudion_loss_hint_changes(), 0);
  EXPECT_EQ(encoder->qaudion_loss_reports(), 6);
}

TEST_F(QaudionOpusLossPolicy, HighLossSwitchesTheHintToThree) {
  qaudion::SetOpusLossPolicySw3(true);
  auto encoder = MakeWireEncoder();
  encoder->OnReceivedUplinkPacketLossFraction(0.05f);
  EXPECT_NEAR(encoder->packet_loss_rate(), 0.03f, 1e-6);
  encoder->OnReceivedUplinkPacketLossFraction(0.15f);
  EXPECT_NEAR(encoder->packet_loss_rate(), 0.03f, 1e-6);  // 3, not more
  EXPECT_EQ(encoder->qaudion_loss_hint_changes(), 1);
}

TEST_F(QaudionOpusLossPolicy, TheHintReleasesOnlyBelowTwoPercentAndIsCounted) {
  qaudion::SetOpusLossPolicySw3(true);
  auto encoder = MakeWireEncoder();
  encoder->OnReceivedUplinkPacketLossFraction(0.05f);
  for (int i = 1; i <= 5; ++i) {
    encoder->OnReceivedUplinkPacketLossFraction(0.0f);
    EXPECT_NEAR(encoder->packet_loss_rate(), 0.03f, 1e-6) << "clean " << i;
  }
  encoder->OnReceivedUplinkPacketLossFraction(0.0f);
  EXPECT_FLOAT_EQ(encoder->packet_loss_rate(), 0.0f);
  EXPECT_EQ(encoder->qaudion_loss_hint_changes(), 2);  // 0 -> 3 -> 0
}

TEST_F(QaudionOpusLossPolicy, WithThePolicyOffTheFloorAndTheCeilingApply) {
  qaudion::SetOpusLossPolicySw3(false);
  auto encoder = MakeWireEncoder();
  EXPECT_FLOAT_EQ(encoder->packet_loss_rate(), 0.1f);
  encoder->OnReceivedUplinkPacketLossFraction(0.0f);
  EXPECT_FLOAT_EQ(encoder->packet_loss_rate(), 0.1f);  // the floor holds
  // The ceiling, on an encoder of its own: the first report initialises the
  // 10 s smoother, a later one at the same instant would hardly move it.
  auto other = MakeWireEncoder();
  other->OnReceivedUplinkPacketLossFraction(0.5f);
  EXPECT_FLOAT_EQ(other->packet_loss_rate(), 0.2f);  // the ceiling holds
}

TEST_F(QaudionOpusLossPolicy, TheRuntimeFloorStillWorksWhilePolicyIsOff) {
  qaudion::SetOpusLossPolicySw3(false);
  qaudion::SetOpusMinPacketLossPercent(0);
  auto encoder = MakeWireEncoder();
  EXPECT_FLOAT_EQ(encoder->packet_loss_rate(), 0.0f);
  qaudion::SetOpusMinPacketLossPercent(15);
  EncodeOneBlock(*encoder);
  EXPECT_FLOAT_EQ(encoder->packet_loss_rate(), 0.15f);
}

TEST_F(QaudionOpusLossPolicy, ASwitchChangeInTheMiddleOfACallIsPickedUp) {
  qaudion::SetOpusLossPolicySw3(true);
  auto encoder = MakeWireEncoder();
  EXPECT_FLOAT_EQ(encoder->packet_loss_rate(), 0.0f);
  qaudion::SetOpusLossPolicySw3(false);
  EncodeOneBlock(*encoder);
  EXPECT_FLOAT_EQ(encoder->packet_loss_rate(), 0.1f);
  qaudion::SetOpusLossPolicySw3(true);
  EncodeOneBlock(*encoder);
  EXPECT_FLOAT_EQ(encoder->packet_loss_rate(), 0.0f);
}

TEST_F(QaudionOpusLossPolicy, ThePolicySeesTheReportsWhileItIsOff) {
  qaudion::SetOpusLossPolicySw3(false);
  auto encoder = MakeWireEncoder();
  encoder->OnReceivedUplinkPacketLossFraction(0.08f);
  qaudion::SetOpusLossPolicySw3(true);
  EncodeOneBlock(*encoder);
  EXPECT_NEAR(encoder->packet_loss_rate(), 0.03f, 1e-6);
}

TEST_F(QaudionOpusLossPolicy, BitrateAndPacketSizeAreNotTouched) {
  qaudion::SetOpusLossPolicySw3(true);
  auto encoder = MakeWireEncoder();
  Buffer encoded;
  size_t bytes_clean = 0;
  size_t bytes_lossy = 0;
  uint32_t ts = 0;
  for (int pass = 0; pass < 2; ++pass) {
    if (pass == 1) {
      encoder->OnReceivedUplinkPacketLossFraction(0.10f);
    }
    for (int block = 0; block < 12; ++block) {
      const std::vector<int16_t> audio(480, 0);
      encoded.Clear();
      const AudioEncoder::EncodedInfo info =
          encoder->Encode(ts, std::span<const int16_t>(audio), &encoded);
      ts += audio.size();
      if (info.encoded_bytes > 0) {
        (pass == 0 ? bytes_clean : bytes_lossy) = info.encoded_bytes;
      }
    }
  }
  EXPECT_EQ(bytes_clean, 32000u / 8 * 60 / 1000);
  EXPECT_EQ(bytes_lossy, 32000u / 8 * 60 / 1000);
}

TEST_F(QaudionOpusLossPolicy, TheEncoderCountsItsPacketsPerCodedModeAndTheOnesWithLbrr) {
  qaudion::SetOpusLossPolicySw3(true);
  auto encoder = MakeWireEncoder();
  encoder->OnReceivedUplinkPacketLossFraction(0.10f);  // hint 3: FEC is asked for
  for (int block = 0; block < 60; ++block) {           // 10 packets of 60 ms
    EncodeOneBlock(*encoder);
  }
  int packets = 0;
  for (int mode = 0; mode < 3; ++mode) {
    EXPECT_GE(encoder->qaudion_tx_packets(mode), 0);
    EXPECT_LE(encoder->qaudion_tx_lbrr(mode), encoder->qaudion_tx_packets(mode));
    packets += encoder->qaudion_tx_packets(mode);
  }
  EXPECT_EQ(packets, 10);
  // CELT-only packets never carry LBRR.
  EXPECT_EQ(encoder->qaudion_tx_lbrr(2), 0);
}

// T23 (P4d): the libopus version and the run-time CPU kernel family reach the
// native log. The tests read the real "Q-AUDION opus-enc" line, written by
// WebRtcOpus_EncoderCreate, through a log sink at WARNING (the severity the
// apps' release sinks admit), and the once-per-process "Q-AUDION opus-dec"
// line of the first decoder. The lines are printed, so a CI log shows the
// exact text a call would put in the apps' logs.
class QaudionOpusRuntimeInfoSink : public LogSink {
 public:
  QaudionOpusRuntimeInfoSink() { LogMessage::AddLogToStream(this, LS_WARNING); }
  ~QaudionOpusRuntimeInfoSink() override { LogMessage::RemoveLogToStream(this); }
  void OnLogMessage(const std::string& message) override {
    OnLogMessage(absl::string_view(message));
  }
  void OnLogMessage(absl::string_view message) override {
    lines_.emplace_back(message);
  }
  // The text of the line from the marker to its end (the sink may prefix the
  // file and line), or "" when there is none.
  std::vector<std::string> Lines(const std::string& marker) const {
    std::vector<std::string> out;
    for (const std::string& line : lines_) {
      const size_t pos = line.find(marker);
      if (pos == std::string::npos) {
        continue;
      }
      std::string text = line.substr(pos);
      while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
        text.pop_back();
      }
      out.push_back(text);
    }
    return out;
  }

 private:
  std::vector<std::string> lines_;
};

TEST(QaudionOpusRuntimeInfo, TheEncoderLogsTheLibraryAndTheKernelFamilyOnCreation) {
  QaudionOpusRuntimeInfoSink sink;
  OpusEncInst* encoder = nullptr;
  ASSERT_EQ(0, WebRtcOpus_EncoderCreate(&encoder, 1, 0, 48000));
  ASSERT_EQ(0, WebRtcOpus_EncoderFree(encoder));

  const std::vector<std::string> lines = sink.Lines("Q-AUDION opus-enc lib=");
  ASSERT_EQ(1u, lines.size());
  printf("T23 sample: %s\n", lines[0].c_str());
  const std::regex shape(
      "Q-AUDION opus-enc lib=libopus ([0-9]+\.[0-9]+\.[0-9]+) "
      "arch=(-?[0-9]) kernel=([a-z0-9.]+)");
  std::smatch m;
  ASSERT_TRUE(std::regex_match(lines[0], m, shape)) << lines[0];
  EXPECT_EQ("1.6.1", m[1].str());
  const int arch = std::stoi(m[2].str());
  EXPECT_EQ(WebRtcOpus_CpuArch(), arch);
  EXPECT_EQ(std::string(WebRtcOpus_CpuArchName(arch)), m[3].str());
#if defined(__x86_64__) || defined(_M_X64)
  // Every x86-64 CPU has SSE2: a build with the run-time query reports at
  // least that, never "c" or -1.
  EXPECT_GE(arch, 2);
  EXPECT_NE("unknown", m[3].str());
#endif
}

TEST(QaudionOpusRuntimeInfo, EveryCreationWritesItsOwnLine) {
  QaudionOpusRuntimeInfoSink sink;
  for (int i = 0; i < 2; ++i) {
    OpusEncInst* encoder = nullptr;
    ASSERT_EQ(0, WebRtcOpus_EncoderCreate(&encoder, 1, 0, 48000));
    ASSERT_EQ(0, WebRtcOpus_EncoderFree(encoder));
  }
  const std::vector<std::string> lines = sink.Lines("Q-AUDION opus-enc lib=");
  ASSERT_EQ(2u, lines.size());
  EXPECT_EQ(lines[0], lines[1]);
}

TEST(QaudionOpusRuntimeInfo, TheKernelNamesAreFixedAndOutOfRangeIsUnknown) {
  EXPECT_STREQ("unknown", WebRtcOpus_CpuArchName(-1));
  EXPECT_STREQ("unknown", WebRtcOpus_CpuArchName(5));
  EXPECT_STREQ("unknown", WebRtcOpus_CpuArchName(1000));
#if defined(__x86_64__) || defined(_M_X64)
  EXPECT_STREQ("c", WebRtcOpus_CpuArchName(0));
  EXPECT_STREQ("sse2", WebRtcOpus_CpuArchName(2));
  EXPECT_STREQ("sse4.1", WebRtcOpus_CpuArchName(3));
  EXPECT_STREQ("avx2", WebRtcOpus_CpuArchName(4));
#elif defined(__aarch64__) || defined(_M_ARM64)
  EXPECT_STREQ("c", WebRtcOpus_CpuArchName(0));
  EXPECT_STREQ("neon", WebRtcOpus_CpuArchName(3));
  EXPECT_STREQ("dotprod", WebRtcOpus_CpuArchName(4));
#endif
  // The cached value does not change.
  EXPECT_EQ(WebRtcOpus_CpuArch(), WebRtcOpus_CpuArch());
}

TEST(QaudionOpusRuntimeInfo, TheFirstDecoderOfTheProcessLogsTheLibraryAndTheKernelFamily) {
  QaudionOpusRuntimeInfoSink sink;
  FieldTrials field_trials = CreateTestFieldTrials("");
  AudioDecoderOpusImpl decoder(field_trials, 1, 16000);
  const std::vector<std::string> lines = sink.Lines("Q-AUDION opus-dec ");
  if (lines.empty()) {
    // The line is written once per process, by whichever decoder comes first;
    // an earlier test of this binary has used it up.
    GTEST_SKIP() << "the opus-dec line of this process was written earlier";
  }
  ASSERT_EQ(1u, lines.size());
  printf("T23 sample: %s\n", lines[0].c_str());
  const std::regex shape(
      "Q-AUDION opus-dec deep_plc_compiled=([01]) osce_compiled=([01]) "
      "codec_plc=([01]) complexity=([0-9]+) lib=libopus ([0-9]+\.[0-9]+\.[0-9]+) "
      "arch=(-?[0-9]) kernel=([a-z0-9.]+)");
  std::smatch m;
  ASSERT_TRUE(std::regex_match(lines[0], m, shape)) << lines[0];
  EXPECT_EQ("1.6.1", m[5].str());
  EXPECT_EQ(WebRtcOpus_CpuArch(), std::stoi(m[6].str()));
  EXPECT_EQ(std::string(WebRtcOpus_CpuArchName(WebRtcOpus_CpuArch())), m[7].str());
}
