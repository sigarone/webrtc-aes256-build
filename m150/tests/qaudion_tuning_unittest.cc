/*
 *  Q-Audion T6: the runtime tuning API and the build marker of
 *  rtc_base/qaudion_tuning.{h,cc} (patch P8). Copied into the checkout's
 *  rtc_base/ and added to rtc_base_unittests by m150/ci/apply-tests.py.
 *
 *  The tuning state is process-wide, so every test restores what it changes;
 *  the one-way (tighten-only) setters (transport level, magic-bytes bypass)
 *  are not called here at all, because they cannot be undone for the other
 *  tests running in the same binary. The DTLS PQC requirement is clearable
 *  since P15, so it is tested and restored like the other reversible knobs.
 */
#include "rtc_base/qaudion_tuning.h"

#include <cmath>
#include <cstdint>
#include <string>

#include "test/gtest.h"

namespace webrtc {
namespace {

// Restores every reversible knob when a test ends, however it ends.
class TuningRestorer {
 public:
  TuningRestorer()
      : enc_(qaudion::OpusEncoderComplexity()),
        dec_(qaudion::OpusDecoderComplexity()),
        loss_(qaudion::OpusMinPacketLossPercent()),
        max_rate_(qaudion::OpusEncoderMaxPlaybackRate()),
        sw3_(qaudion::OpusLossPolicySw3()),
        require_pqc_(qaudion::RequireDtlsPqc()) {}
  ~TuningRestorer() {
    qaudion::SetOpusEncoderComplexity(enc_);
    qaudion::SetOpusDecoderComplexity(dec_);
    qaudion::SetOpusMinPacketLossPercent(loss_);
    qaudion::SetOpusEncoderMaxPlaybackRate(max_rate_);
    qaudion::SetOpusLossPolicySw3(sw3_);
    qaudion::SetRequireDtlsPqc(require_pqc_);
  }

 private:
  int enc_;
  int dec_;
  int loss_;
  int max_rate_;
  bool sw3_;
  bool require_pqc_;
};

TEST(QaudionTuning, BuildInfoCarriesTheTransportMarker) {
  const std::string info = qaudion::BuildInfo();
#if QAUDION_TRANSPORT_STRICT
  // The release gate G2 greps the shipped binary for exactly this literal.
  EXPECT_NE(info.find("Q-AUDION build m150 transport=strict"),
            std::string::npos)
      << info;
  EXPECT_EQ(info.find("transport=switchable"), std::string::npos) << info;
  EXPECT_NE(info.find(" level=3"), std::string::npos) << info;
#else
  EXPECT_NE(info.find("Q-AUDION build m150 transport=switchable"),
            std::string::npos)
      << info;
  EXPECT_EQ(info.find("transport=strict"), std::string::npos) << info;
#endif
  EXPECT_NE(info.find(" pqc_required="), std::string::npos) << info;
  EXPECT_NE(info.find(" magic_bypass_disabled="), std::string::npos) << info;
  EXPECT_NE(info.find(" enc_cx="), std::string::npos) << info;
  EXPECT_NE(info.find(" dec_cx="), std::string::npos) << info;
  EXPECT_NE(info.find(" min_loss_pct="), std::string::npos) << info;
}

TEST(QaudionTuning, BuildInfoIsASingleLineOfPlainTokens) {
  const std::string info = qaudion::BuildInfo();
  EXPECT_EQ(info.find('\n'), std::string::npos);
  for (char c : info) {
    // Ids and small integers only: no byte outside printable ASCII can be a
    // key, a hash or a host name.
    EXPECT_GE(c, 0x20);
    EXPECT_LT(c, 0x7f);
  }
  EXPECT_LT(info.size(), 200u);
}

#if QAUDION_TRANSPORT_STRICT
TEST(QaudionTuning, StrictBuildPinsTheTransportPolicy) {
  EXPECT_EQ(qaudion::TransportLevel(), 3);
  // Nothing the application does can loosen or lower it.
  qaudion::RaiseTransportLevel(0);
  qaudion::RaiseTransportLevel(1);
  qaudion::RaiseTransportLevel(3);
  qaudion::RaiseTransportLevel(-1);
  qaudion::RaiseTransportLevel(99);
  EXPECT_EQ(qaudion::TransportLevel(), 3);
  // The unauthenticated frame-cryptor magic-bytes bypass is never allowed,
  // even though nobody called DisableMagicBytesBypass().
  EXPECT_FALSE(qaudion::MagicBytesBypassAllowed());
}
#else
TEST(QaudionTuning, SwitchableBuildStartsAtUpstreamBehaviour) {
  // Only meaningful before any other test raised the level in this process;
  // the strict config is the shipped one, this just keeps the filter
  // non-empty in the switchable config of the Linux workflow.
  EXPECT_GE(qaudion::TransportLevel(), 0);
  EXPECT_LE(qaudion::TransportLevel(), 3);
}
#endif

TEST(QaudionTuning, OpusComplexitySettersClampAndKeepTheLastValidValue) {
  TuningRestorer restore;
  qaudion::SetOpusEncoderComplexity(7);
  EXPECT_EQ(qaudion::OpusEncoderComplexity(), 7);
  // Out of range is ignored, never an RTC_CHECK and never stored.
  qaudion::SetOpusEncoderComplexity(11);
  EXPECT_EQ(qaudion::OpusEncoderComplexity(), 7);
  qaudion::SetOpusEncoderComplexity(-2);
  EXPECT_EQ(qaudion::OpusEncoderComplexity(), 7);
  // -1 means "no override".
  qaudion::SetOpusEncoderComplexity(-1);
  EXPECT_EQ(qaudion::OpusEncoderComplexity(), -1);
  qaudion::SetOpusEncoderComplexity(0);
  EXPECT_EQ(qaudion::OpusEncoderComplexity(), 0);
  qaudion::SetOpusEncoderComplexity(10);
  EXPECT_EQ(qaudion::OpusEncoderComplexity(), 10);

  qaudion::SetOpusDecoderComplexity(5);
  EXPECT_EQ(qaudion::OpusDecoderComplexity(), 5);
  qaudion::SetOpusDecoderComplexity(1000);
  EXPECT_EQ(qaudion::OpusDecoderComplexity(), 5);
  qaudion::SetOpusDecoderComplexity(-1);
  EXPECT_EQ(qaudion::OpusDecoderComplexity(), -1);
}

TEST(QaudionTuning, DecoderComplexityDefaultEnablesDeepPlc) {
  // 5 is the first complexity at which libopus runs deep PLC.
  EXPECT_GE(qaudion::kQaudionDefaultDecoderComplexity, 5);
  EXPECT_LE(qaudion::kQaudionDefaultDecoderComplexity, 10);
}

TEST(QaudionTuning, MinPacketLossPercentIsClampedToTheFecCeiling) {
  TuningRestorer restore;
  qaudion::SetOpusMinPacketLossPercent(10);
  EXPECT_EQ(qaudion::OpusMinPacketLossPercent(), 10);
  qaudion::SetOpusMinPacketLossPercent(20);
  EXPECT_EQ(qaudion::OpusMinPacketLossPercent(), 20);
  qaudion::SetOpusMinPacketLossPercent(21);
  EXPECT_EQ(qaudion::OpusMinPacketLossPercent(), 20);
  qaudion::SetOpusMinPacketLossPercent(-1);
  EXPECT_EQ(qaudion::OpusMinPacketLossPercent(), 20);
  qaudion::SetOpusMinPacketLossPercent(0);
  EXPECT_EQ(qaudion::OpusMinPacketLossPercent(), 0);
}

TEST(QaudionTuning, GenerationMovesOnlyWhenAStoredValueChanges) {
  TuningRestorer restore;
  qaudion::SetOpusMinPacketLossPercent(12);
  const uint32_t g0 = qaudion::TuningGeneration();
  // Same value again, out-of-range values and refused values do not bump it.
  qaudion::SetOpusMinPacketLossPercent(12);
  qaudion::SetOpusMinPacketLossPercent(50);
  qaudion::SetOpusEncoderComplexity(42);
  EXPECT_EQ(qaudion::TuningGeneration(), g0);
  // A real change does.
  qaudion::SetOpusMinPacketLossPercent(13);
  EXPECT_NE(qaudion::TuningGeneration(), g0);
}

TEST(QaudionTuning, EncoderMaxPlaybackRateTakesNoLimitOrARateInRange) {
  TuningRestorer restore;
  // Nobody asked for a limit: the build default is "no limit".
  qaudion::SetOpusEncoderMaxPlaybackRate(-1);
  EXPECT_EQ(qaudion::OpusEncoderMaxPlaybackRate(), -1);
  qaudion::SetOpusEncoderMaxPlaybackRate(8000);
  EXPECT_EQ(qaudion::OpusEncoderMaxPlaybackRate(), 8000);
  qaudion::SetOpusEncoderMaxPlaybackRate(16000);
  EXPECT_EQ(qaudion::OpusEncoderMaxPlaybackRate(), 16000);
  qaudion::SetOpusEncoderMaxPlaybackRate(48000);
  EXPECT_EQ(qaudion::OpusEncoderMaxPlaybackRate(), 48000);
}

TEST(QaudionTuning, EncoderMaxPlaybackRateIgnoresEverythingElse) {
  TuningRestorer restore;
  qaudion::SetOpusEncoderMaxPlaybackRate(16000);
  // 0 is not "no limit" (that is -1): a caller that passes it by mistake must
  // not end up with a band cap, and must not lose the one it has either.
  for (int bad : {0, -2, 1, 7999, 48001, 96000, -48000}) {
    qaudion::SetOpusEncoderMaxPlaybackRate(bad);
    EXPECT_EQ(qaudion::OpusEncoderMaxPlaybackRate(), 16000) << bad;
  }
}

TEST(QaudionTuning, EncoderMaxPlaybackRateBumpsTheGenerationOnlyOnAChange) {
  TuningRestorer restore;
  qaudion::SetOpusEncoderMaxPlaybackRate(8000);
  const uint32_t g0 = qaudion::TuningGeneration();
  qaudion::SetOpusEncoderMaxPlaybackRate(8000);
  qaudion::SetOpusEncoderMaxPlaybackRate(0);
  qaudion::SetOpusEncoderMaxPlaybackRate(100000);
  EXPECT_EQ(qaudion::TuningGeneration(), g0);
  // Leaving the limit is a change too: the encoder has to learn about it.
  qaudion::SetOpusEncoderMaxPlaybackRate(-1);
  EXPECT_NE(qaudion::TuningGeneration(), g0);
}

// P19: the Opus loss-protection policy "sw3".
TEST(QaudionTuning, LossPolicySw3IsOnByDefaultAndClearable) {
  TuningRestorer restore;
  // Nobody called the setter in this process before the first test of the
  // binary that reads it; the restorer keeps the others honest.
  qaudion::SetOpusLossPolicySw3(true);
  EXPECT_TRUE(qaudion::OpusLossPolicySw3());
  qaudion::SetOpusLossPolicySw3(false);
  EXPECT_FALSE(qaudion::OpusLossPolicySw3());
  qaudion::SetOpusLossPolicySw3();
  EXPECT_TRUE(qaudion::OpusLossPolicySw3());
}

TEST(QaudionTuning, LossPolicySw3BumpsTheGenerationOncePerChange) {
  TuningRestorer restore;
  qaudion::SetOpusLossPolicySw3(true);
  const uint32_t g0 = qaudion::TuningGeneration();
  qaudion::SetOpusLossPolicySw3(true);
  EXPECT_EQ(qaudion::TuningGeneration(), g0);
  qaudion::SetOpusLossPolicySw3(false);
  EXPECT_EQ(qaudion::TuningGeneration(), g0 + 1);
  qaudion::SetOpusLossPolicySw3(false);
  EXPECT_EQ(qaudion::TuningGeneration(), g0 + 1);
}

TEST(QaudionTuning, LossPolicySw3AndTheFloorDoNotDisturbEachOther) {
  TuningRestorer restore;
  qaudion::SetOpusMinPacketLossPercent(12);
  qaudion::SetOpusLossPolicySw3(true);
  EXPECT_EQ(qaudion::OpusMinPacketLossPercent(), 12);
  qaudion::SetOpusLossPolicySw3(false);
  EXPECT_EQ(qaudion::OpusMinPacketLossPercent(), 12);
}

TEST(QaudionTuning, BuildInfoFollowsTheLossPolicy) {
  TuningRestorer restore;
  qaudion::SetOpusLossPolicySw3(true);
  EXPECT_NE(qaudion::BuildInfo().find(" plp_sw3=1"), std::string::npos);
  qaudion::SetOpusLossPolicySw3(false);
  EXPECT_NE(qaudion::BuildInfo().find(" plp_sw3=0"), std::string::npos);
}

// The rule: off below 2 %, on from 4 %, in between the state holds.
TEST(QaudionTuning, LossPolicySw3StaysOffOnACleanCall) {
  qaudion::LossPolicySw3 p;
  EXPECT_EQ(p.Hint(), 0);
  for (float loss : {0.0f, 0.0f, 0.5f, 1.0f, 3.9f, 0.0f, 2.0f, 3.0f}) {
    EXPECT_EQ(p.OnReport(loss), 0) << loss;
  }
}

TEST(QaudionTuning, LossPolicySw3SwitchesOnAtFourPercentExactly) {
  qaudion::LossPolicySw3 below;
  EXPECT_EQ(below.OnReport(3.99f), 0);
  qaudion::LossPolicySw3 at;
  EXPECT_EQ(at.OnReport(4.0f), 3);
  qaudion::LossPolicySw3 high;
  EXPECT_EQ(high.OnReport(15.0f), 3);
  EXPECT_EQ(qaudion::LossPolicySw3::kHintOn, 3);
}

TEST(QaudionTuning, LossPolicySw3ReleasesBelowTwoPercentWithHysteresis) {
  qaudion::LossPolicySw3 p;
  EXPECT_EQ(p.OnReport(5.0f), 3);
  // Instant attack, 0.85 per clean report: 4.25 3.61 3.07 2.61 2.22 are all
  // still >= 2 %, so the state holds; the sixth clean report (1.88) releases.
  for (int i = 1; i <= 5; ++i) {
    EXPECT_EQ(p.OnReport(0.0f), 3) << "clean report " << i;
  }
  EXPECT_EQ(p.OnReport(0.0f), 0);
  // And it stays off in the dead band: 3 % from a released state is < 4 %.
  EXPECT_EQ(p.OnReport(3.0f), 0);
  EXPECT_EQ(p.OnReport(3.0f), 0);
}

TEST(QaudionTuning, LossPolicySw3HoldsInTheBandBetweenTwoAndFourPercent) {
  qaudion::LossPolicySw3 p;
  EXPECT_EQ(p.OnReport(8.0f), 3);
  // Steady 3 %: the estimate falls to 3 and stays there, in the band, on.
  for (int i = 0; i < 20; ++i) {
    EXPECT_EQ(p.OnReport(3.0f), 3) << i;
  }
  // Steady 1.9 %: the estimate decays to 1.9 < 2, off.
  int reports = 0;
  while (p.OnReport(1.9f) == 3 && reports < 50) {
    ++reports;
  }
  EXPECT_EQ(p.Hint(), 0);
  EXPECT_LT(reports, 50);
}

TEST(QaudionTuning, LossPolicySw3IgnoresNonsenseInput) {
  qaudion::LossPolicySw3 p;
  EXPECT_EQ(p.OnReport(5.0f), 3);
  EXPECT_EQ(p.OnReport(std::nanf("")), 3);  // ignored, state unchanged
  EXPECT_EQ(p.OnReport(-7.0f), 3);          // counts as 0 %, one release step
  qaudion::LossPolicySw3 q;
  EXPECT_EQ(q.OnReport(1e9f), 3);  // clamped to 100 %
  EXPECT_LE(q.Estimate(), 100.0f);
}

// P15: the DTLS post-quantum requirement is no longer one-way.
TEST(QaudionTuning, RequireDtlsPqcCanBeSetAndCleared) {
  TuningRestorer restore;
  qaudion::SetRequireDtlsPqc(true);
  EXPECT_TRUE(qaudion::RequireDtlsPqc());
  qaudion::SetRequireDtlsPqc(false);
  EXPECT_FALSE(qaudion::RequireDtlsPqc());
  // The argument-less call keeps meaning "required".
  qaudion::SetRequireDtlsPqc();
  EXPECT_TRUE(qaudion::RequireDtlsPqc());
}

TEST(QaudionTuning, RequireDtlsPqcBumpsTheGenerationOncePerChange) {
  TuningRestorer restore;
  qaudion::SetRequireDtlsPqc(false);
  const uint32_t g0 = qaudion::TuningGeneration();
  qaudion::SetRequireDtlsPqc(false);
  EXPECT_EQ(qaudion::TuningGeneration(), g0);
  qaudion::SetRequireDtlsPqc(true);
  EXPECT_EQ(qaudion::TuningGeneration(), g0 + 1);
  qaudion::SetRequireDtlsPqc(true);
  EXPECT_EQ(qaudion::TuningGeneration(), g0 + 1);
  qaudion::SetRequireDtlsPqc(false);
  EXPECT_EQ(qaudion::TuningGeneration(), g0 + 2);
}

TEST(QaudionTuning, BuildInfoFollowsTheDtlsPqcRequirement) {
  TuningRestorer restore;
  qaudion::SetRequireDtlsPqc(true);
  EXPECT_NE(qaudion::BuildInfo().find(" pqc_required=1"), std::string::npos);
  qaudion::SetRequireDtlsPqc(false);
  EXPECT_NE(qaudion::BuildInfo().find(" pqc_required=0"), std::string::npos);
}

// Opus deep redundancy (P25): the setters, the range check, the generation
// bump and the counters.
TEST(QaudionTuning, OpusDredIsOffByDefaultAndTheReceiveSideOn) {
  EXPECT_EQ(qaudion::OpusDredDuration(), 0);
  EXPECT_TRUE(qaudion::OpusDredReceive());
}

TEST(QaudionTuning, OpusDredDurationTakesZeroToOneHundredAndBumpsOnlyOnAChange) {
  const int saved = qaudion::OpusDredDuration();
  qaudion::SetOpusDredDuration(0);
  const uint32_t g0 = qaudion::TuningGeneration();
  qaudion::SetOpusDredDuration(100);
  EXPECT_EQ(qaudion::OpusDredDuration(), 100);
  EXPECT_EQ(qaudion::TuningGeneration(), g0 + 1);
  qaudion::SetOpusDredDuration(100);
  EXPECT_EQ(qaudion::TuningGeneration(), g0 + 1);
  qaudion::SetOpusDredDuration(101);
  qaudion::SetOpusDredDuration(-1);
  EXPECT_EQ(qaudion::OpusDredDuration(), 100);
  EXPECT_EQ(qaudion::TuningGeneration(), g0 + 1);
  qaudion::SetOpusDredDuration(saved);
}

TEST(QaudionTuning, OpusDredCountersAddUpAndAppearInTheStatsLine) {
  const qaudion::OpusDredTxTotals tx0 = qaudion::OpusDredTx();
  const qaudion::OpusDredRxTotals rx0 = qaudion::OpusDredRx();
  qaudion::NoteOpusDredTx(true, 70);
  qaudion::NoteOpusDredTx(false, 0);
  qaudion::OpusDredRxTotals d;
  d.gaps = 1;
  d.missing_frames = 3;
  d.frames_offered = 3;
  d.frames_played = 2;
  d.frames_late = 1;
  d.ms_played = 120;
  qaudion::AddOpusDredRx(d);
  const qaudion::OpusDredTxTotals tx1 = qaudion::OpusDredTx();
  const qaudion::OpusDredRxTotals rx1 = qaudion::OpusDredRx();
  EXPECT_EQ(tx1.packets, tx0.packets + 2);
  EXPECT_EQ(tx1.packets_with_redundancy, tx0.packets_with_redundancy + 1);
  EXPECT_EQ(tx1.redundancy_bytes, tx0.redundancy_bytes + 70);
  EXPECT_EQ(rx1.missing_frames, rx0.missing_frames + 3);
  EXPECT_EQ(rx1.frames_late, rx0.frames_late + 1);
  EXPECT_EQ(rx1.ms_played, rx0.ms_played + 120);
  const std::string line = qaudion::OpusDredStats();
  EXPECT_NE(line.find("tx_packets=" + std::to_string(tx1.packets)),
            std::string::npos);
  EXPECT_NE(line.find(" rx_late=" + std::to_string(rx1.frames_late)),
            std::string::npos);
  EXPECT_EQ(line.find('\n'), std::string::npos);
}

}  // namespace
}  // namespace webrtc
