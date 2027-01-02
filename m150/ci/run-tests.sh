#!/bin/sh
# run-tests.sh - run the T1-T12 unit-test filters (webrtc-plan.md v2 §6.1)
# against already-built rtc_unittests / modules_unittests. Shared by
# test-m150-patches.yml (Linux x64) and build-m150-windows.yml (Windows x64)
# so the filters live in exactly one place.
#
# usage: run-tests.sh <out_dir> <strict|switchable> [exe_suffix]
#   <out_dir>      GN output dir holding rtc_unittests, modules_unittests and
#                  peerconnection_unittests
#   <config>       strict | switchable (rtc_qaudion_transport_strict)
#   [exe_suffix]   ".exe" on Windows, empty elsewhere
# exit: 0 all selected filters passed | 1 a test failed or a filter matched
#       nothing (a filter that matches no test would silently pass) | 2 usage
set -eu

usage() { echo "usage: $0 <out_dir> <strict|switchable> [exe_suffix]" >&2; exit 2; }
[ $# -ge 2 ] && [ $# -le 3 ] || usage
OUT=$1
CONFIG=$2
EXE=${3:-}
case "$CONFIG" in strict|switchable) ;; *) usage ;; esac
[ -d "$OUT" ] || { echo "::error::run-tests: $OUT is not a directory" >&2; exit 2; }

# T1 (SRTP): api/crypto/crypto_options_unittest.cc already covers exactly
# the function P6 rewrites (CryptoOptions::GetSupportedDtlsSrtpCryptoSuites).
T1_FILTER="CryptoOptionsTest.GetSupportedDtlsSrtpCryptoSuites*"
# T2 (DTLS): rtc_base/ssl_stream_adapter_unittest.cc's value-parameterized
# DTLS-version fixture, run across DTLS 1.2 x 1.3 (client x server) - covers
# the version/cipher outcomes in the plan's §6.1 table, plus
# TestGetSslGroupIdWithPqc (X25519MLKEM768 negotiation, P7's other half).
# It does not cover the plan's stock-client/INCOMPATIBLE_CIPHERSUITE/
# QaudionHandshakeMeetsPolicy rows - those need real cross-version fixtures
# this file doesn't have; still open.
T2_FILTER="*SSLStreamAdapterTestDTLSHandshakeVersion*"
# T3 (FEC floor): closest existing coverage for the packet-loss-rate bound
# P5's OpusMinPacketLossPercent() feeds into (0.2 = 20%, the same ceiling
# P5 clamps its own floor to).
T3_FILTER="*AudioEncoderOpusTest.PacketLossRateUpperBounded*"
# T4 (decoder PLC): closest existing coverage that exercises the PLC/FEC
# decode paths P4b's WebRtcOpus_Decode wraps (deep PLC/OSCE themselves are
# only compiled in on arm64/x64, see P4a).
T4_FILTER="*AudioDecoderOpusTest*Plc*:*AudioDecoderOpusTest*Fec*"
# T5 (encoder complexity): direct existing coverage for
# AudioEncoderOpusImpl::GetNewComplexity(), which P5's qaudion override
# sits next to (SetTargetBitrate must not clobber an active override).
T5_FILTER="AudioEncoderOpusTest.ConfigComplexityAdaptation"
# T6 (BuildInfo/transport markers, runtime tuning API, and since P15 the
# clearable DTLS PQC requirement: set/read/clear, one generation bump per
# change): rtc_base/
# qaudion_tuning_unittest.cc, added to rtc_base_unittests by m150/ci/
# apply-tests.py (the tests are not part of the shipped patch series). Both
# configs: the marker and the pinned/tighten-only semantics differ by
# QAUDION_TRANSPORT_STRICT inside the test itself.
T6_FILTER="QaudionTuning.*"
# T7-T9 (P12, frame anti-replay). Unlike T1/T2 these run in BOTH configs: the
# FrameCryptor code path is identical in strict and switchable builds.
# T7 (KAT): the real FrameCryptorTransformer opens every wire vector of the
# shared frame-crypto KAT (api/crypto/frame_crypto_kat_vectors.inc, generated
# by m150/ci/kat2inc.py from m150/kat/group-calls-v2-frame-crypto.json),
# re-seals every plaintext byte-for-byte and replays the replay scenarios.
T7_FILTER="FrameCryptorKat.*"
# T8 (replay window): window logic (reorder 255/256, duplicate, shift >= 256,
# top = 0xFFFFFFFF, cap 64, GC on key change, reflection) and real
# FrameCryptorTransformer pairs (duplicate dropped without any failure state,
# second receiver of a participant, counter continuity, exhaustion, H.264 IV
# that needs RBSP escaping).
T8_FILTER="FrameReplayWindow.*:FrameCryptorReplay.*"
# T9 (upstream gtests): the 7 pre-existing FrameCryptor / KeyProvider /
# DataPacketCryptor tests (compiled but never run before P12), moved to the
# 32-byte keys P1 requires, plus the P1/P12 key-provider checks.
T9_FILTER="FrameCryptor.*:KeyProvider.*:DataPacketCryptor.*:SifTransformTest.*:H264PpsIdTransformTest.*:ParseH264IdrPpsId.*"
# T10 (P9): the certificate stats cache must not keep a pair taken before
# the remote certificate was known, plus the upstream cache test it must not
# break. Both configs.
# Both are TEST_P: the full gtest name is "<instantiation>/RTCStatsCollectorTest.<name>/<n>",
# so the filter needs the leading wildcard (without it the filter matched nothing).
T10_FILTER="*RTCStatsCollectorTest*CertificateStatsCache*"
# T11 (strict transport, negative tests): a stock-like peer (DTLS 1.2 only,
# AES-128 SRTP only, no DTLS-SRTP) must NOT connect to a strict peer, plus the
# positive controls (strict peers negotiate DTLS 1.3 / TLS_AES_256_GCM_SHA384 /
# AEAD_AES_256_GCM / X25519MLKEM768) and the strict CryptoOptions. Spliced into
# ssl_stream_adapter_unittest.cc by m150/ci/apply-tests.py. Strict config only
# (the tests are compiled out of the switchable one).
# T11d (P15, QaudionStrictPqcRequirementTest.*): a client limited to X25519 is
# refused while the DTLS PQC requirement is on and accepted once it is cleared.
T11_FILTER="*QaudionStrict*"
# T12 (P13, Opus encoder band ceiling): the real AudioEncoderOpusImpl with the
# 60 ms / 32 kbps CBR wire policy - a cap set before the call is narrowband
# from the first packet, a wideband cap never codes above wideband, the SDP
# limit stays a hard ceiling, a cap set and lifted in the middle of a call
# takes hold and releases, every packet keeps its size. Spliced into
# audio_encoder_opus_unittest.cc by m150/ci/apply-tests.py. Both configs.
T12_FILTER="QaudionOpusBandLimit.*"
# T22 (P19, Opus loss-protection policy sw3): the real AudioEncoderOpusImpl with
# the 60 ms / 32 kbps CBR wire policy - hint 0 on a clean call, 3 from 4 %
# reported loss, released below 2 %, hysteresis in between, the floor and the
# 20 % ceiling of P5 with the policy off, a switch change in the middle of a
# call, the hint-change counter, packet size untouched. Same file and splice as
# T12. The rule itself (QaudionTuning.LossPolicySw3*) is in T6. Both configs.
T22_FILTER="QaudionOpusLossPolicy.*"
# T23 (P4d, modules_unittests): the "Q-AUDION opus-enc lib=.. arch=.. kernel=.." line of
# a real encoder and the once-per-process "Q-AUDION opus-dec" line of the first decoder,
# read through a log sink at WARNING (exact shape, libopus 1.6.1, the kernel family of
# the host CPU, one line per created encoder); the sample lines are printed. Same file
# and splice as T12. Both configs.
T23_FILTER="QaudionOpusRuntimeInfo.*"
# T24 + T25 (P25/P26, modules_unittests, 14 tests): deep redundancy. T24: off by default; on, the real
# encoder sends redundancy, no in-band FEC, hint 10 %, packets of the same size, switchable mid-call,
# out-of-range values ignored, the stats line. T25: the real decoder offers the frames a gap lost from
# the next packet's redundancy (oldest first, priority 2), decodes them in order, counts late and
# superseded frames, honours the receive switch, ignores an unknown format version. Same file and
# splice as T12; the tuning counters are in T6. Both configs.
T24_FILTER="OpusDred.*:OpusDredReceive.*"

# T13-T17 (U-* upstream fixes): the unit tests of the code those patches touch.
# T13 (modules_unittests): RTP packetizers, forward error correction, the video packet
# buffer, NetEq DspHelper, the H.264 RTP depacketizer, reference finder and VP9 frame
# buffer pool. T14 (rtc_unittests): STUN messages. T15 (peerconnection_unittests):
# SDP offer/answer. T16 (dcsctp_unittests): SCTP socket, state cookie, outstanding
# data. T17 (common_video_unittests): H.264 SPS parser and common helpers, frame
# buffer pool. T16-T19 are separate binaries that only the Linux test job builds.
# All run in both configs.
T13_FILTER="*RtpFec*:*RtpPacketizer*:*PacketBuffer*:*FecTest*:TestRtpFrameReferenceFinder.*:DspHelper.*:VideoRtpDepacketizerH264Test.*:Vp9FrameBufferPoolTest.*"
T14_FILTER="StunTest.*"
T15_FILTER="SdpOfferAnswerTest.*"
T16_FILTER="DcSctpSocket*:StateCookieTest.*:OutstandingDataTest.*"
T17_FILTER="H264SpsParserTest.*:H264CommonTest.*:*FrameBufferPool*"
# T18 (modules_tests): the VP8/VP9 decoder and encoder tests (video_coding_modules_tests,
# they run on the resource files of src/resources that the sync step fetches).
T18_FILTER="*TestVp8Impl*:*TestVp9Impl*"
# T19 (video_tests): the receive-side RTP handling, incl. the
# sequence number recovery. modules_unittests (T13) also runs TestRtpFrameReferenceFinder.
T19_FILTER="*RtpVideoStreamReceiver2*"
# T20 (P17, P18): the pre-sealed audio relay and tap, and strict frame protection
# at the FrameCryptor (rtc_unittests). T21: the channel tests (audio_engine_tests:
# encoder frames never reach the transport, a pushed frame reaches it with its
# timestamp/SSRC/payload type, a frame before StartSend is dropped, the tap gets
# the frame fields, strict frame protection on the channels). Both configs.
T20_FILTER="PresealedAudioSendRelay.*:PresealedAudioReceiveTap.*:PresealedAudioInterop.*:StrictFrameProtection.*"
T21_FILTER="ChannelSendTest.Presealed*:ChannelSendTest.*StrictFrameProtection*:ChannelReceiveTest.Presealed*:ChannelReceiveTest.*StrictFrameProtection*"

any=0
dead=0
# <name>:<binary>:<filter>. In the strict config, T1/T2 are the upstream
# expectations that P6/P7 deliberately change (AES-128 / non-GCM SRTP suites,
# DTLS 1.2 handshakes), so they are expected to fail there by design and are
# run only in the switchable config, where level 0 must stay byte-for-byte
# upstream (LiveKit default).
for spec in "T1:rtc_unittests:$T1_FILTER" "T2:rtc_unittests:$T2_FILTER" \
            "T3:modules_unittests:$T3_FILTER" "T4:modules_unittests:$T4_FILTER" \
            "T5:modules_unittests:$T5_FILTER" "T6:rtc_unittests:$T6_FILTER" \
            "T7:rtc_unittests:$T7_FILTER" "T8:rtc_unittests:$T8_FILTER" \
            "T9:rtc_unittests:$T9_FILTER" \
            "T10:peerconnection_unittests:$T10_FILTER" \
            "T11:rtc_unittests:$T11_FILTER" "T12:modules_unittests:$T12_FILTER" \
            "T13:modules_unittests:$T13_FILTER" "T14:rtc_unittests:$T14_FILTER" \
            "T15:peerconnection_unittests:$T15_FILTER" "T16:dcsctp_unittests:$T16_FILTER" \
            "T17:common_video_unittests:$T17_FILTER" "T18:modules_tests:$T18_FILTER"             "T19:video_tests:$T19_FILTER" \
            "T20:rtc_unittests:$T20_FILTER" "T21:audio_engine_tests:$T21_FILTER"             "T22:modules_unittests:$T22_FILTER" "T23:modules_unittests:$T23_FILTER" "T24:modules_unittests:$T24_FILTER"; do
  name=${spec%%:*}
  rest=${spec#*:}
  bin=${rest%%:*}
  filt=${rest#*:}
  if [ -z "$filt" ]; then
    echo "::warning::$name: no gtest filter set yet - skipped"
    continue
  fi
  if [ "$CONFIG" = strict ] && { [ "$name" = T1 ] || [ "$name" = T2 ]; }; then
    echo "::notice::$name: upstream-behaviour test, intentionally changed by P6/P7 in strict builds - run in the switchable config only"
    continue
  fi
  if [ "$CONFIG" = switchable ] && [ "$name" = T11 ]; then
    echo "::notice::$name: strict-transport negative tests, compiled out of the switchable config - run in the strict config only"
    continue
  fi
  if { [ "$name" = T16 ] || [ "$name" = T17 ] || [ "$name" = T18 ] || [ "$name" = T19 ] || [ "$name" = T21 ]; } && [ ! -e "$OUT/$bin$EXE" ]; then
    echo "::notice::$name: $bin is not built in this job - skipped"
    continue
  fi
  n=$("$OUT/$bin$EXE" "--gtest_filter=$filt" --gtest_list_tests | grep -c '^  ' || true)
  # Minimum number of tests a filter must select. T6/T11 are ours: if a guard
  # (#if) ever drops most of them the remaining few must not keep the job green.
  min=1
  case "$name" in T6) min=16 ;; T11) min=14 ;; T12) min=4 ;; T23) min=4 ;; T24) min=14 ;; T18) min=20 ;; T20) min=20 ;; T21) min=8 ;; esac
  if [ "${n:-0}" -lt "$min" ]; then
    echo "::error::$name: filter '$filt' selects ${n:-0} test(s) in $bin, expected at least $min - the check would silently pass"
    exit 1
  fi
  # Every pattern of the filter has to select at least one test: a dead pattern in
  # a group that otherwise passes would hide that the code it names is not tested.
  oldifs=$IFS; IFS=:
  for pat in $filt; do
    IFS=$oldifs
    case "$pat" in -*) continue ;; esac
    pn=$("$OUT/$bin$EXE" "--gtest_filter=$pat" --gtest_list_tests | grep -c '^  ' || true)
    if [ "${pn:-0}" -lt 1 ]; then
      echo "::error::$name: pattern '$pat' selects 0 tests in $bin"
      dead=1
    fi
    IFS=:
  done
  IFS=$oldifs
  echo "::group::$name ($bin, $n tests, $filt)"
  "$OUT/$bin$EXE" "--gtest_filter=$filt"
  echo "::endgroup::"
  any=$((any + 1))
done
if [ "${dead:-0}" -ne 0 ]; then
  echo "::error::run-tests: one or more filter patterns select no test (see above)"
  exit 1
fi
if [ "$any" -eq 0 ]; then
  echo "::warning::no T1-T19 filters ran - build-only smoke passed, no tests ran"
fi
echo "run-tests: $any filter group(s) passed ($CONFIG)"
