// Node-API binding over the vendored libopus (xiph/opus @ 22244de5, v1.6.1, see
// PINS.md), built WITH deep PLC (FARGAN), OSCE (LACE/NoLACE) AND deep redundancy
// (DRED, RDO-VAE).
//
// This file is a derivative of qaudion-desktop's private
// native/opus_addon.cc (deep-PLC only). Two differences from that file:
//   1. BuildInfo() additionally reports `osceCompiled` (compile-time,
//      #ifdef ENABLE_OSCE) so a caller can tell an OSCE build from a
//      deep-PLC-only build without guessing from the version string.
//   2. The Decoder constructor takes an optional `complexity` (default 5,
//      identical to the private repo's hardcoded value) instead of always
//      forcing 5. OSCE only engages at complexity 6 (LACE) or 7 (NoLACE);
//      forcing 5 unconditionally here would compile OSCE in and then never
//      let a caller turn it on. Reset() re-arms whatever complexity the
//      instance was constructed with, not a hardcoded constant — same
//      "silent regression on reset" bug class the private repo's own
//      comment on OPUS_RESET_STATE already flags for complexity 5.
//
// Everything else (surface, PCM convention, ctl passthrough) is unchanged
// from the private repo's file — see that file's own header comment for the
// full rationale (@evan/opus's silent no-op, why ctl is generic, etc.).
//
// Generic ctl(request, value) (closed with desktop-opus-dred-1; the defect came with the first version of
// this file): it used to pass an int to libopus for ANY request, so a GET request given a value made libopus
// write through an integer taken as a pointer. Now an explicit allow-list decides, per request, whether it is
// a SET (integer value required, range checked here before libopus is called), a GET (no value allowed;
// libopus gets a real out-pointer; the result is returned), or the argument-less reset. Everything else
// (unknown numbers, the blob/loader requests, a value of the wrong kind, a value out of range, a non-integer or
// non-int32 number) returns OPUS_BAD_ARG (-1) without reaching libopus. A non-number argument is a TypeError.
// Not exposed on purpose: the DNN blob loader, the final-range getter (unsigned out value), the extension and
// OSCE-bandwidth switches, and anything else not listed below.
//
// Deep redundancy (added with desktop-opus-dred-1; every existing export and its
// behaviour is unchanged):
//   Encoder.setRedundancy(units) / getRedundancy()   history per packet, units of
//                       10 ms, 0..100, 0 = off (OPUS_SET_DRED_DURATION);
//   Decoder.offerRedundancy(packet)        -> reach in samples, or a negative libopus code;
//   Decoder.recoverableFrames(frameSize)   -> whole frames of that size, at most 16;
//   Decoder.decodeRecovered(distance, frameSize) -> PCM Buffer of the frame `distance`
//                       frames before the offered packet;
//   Decoder.clearRedundancy();  buildInfo(): redundancyCompiled, kernel.
// The logic follows the engine's stand-alone codec (m150/patches/P27): parse with
// deferred processing, the neural pass once per offered packet on the first
// decodeRecovered, offset = distance * frameSize, everything bounded.
// Argument discipline of the NEW methods: a wrong type throws TypeError, a number
// outside its range throws RangeError (non-integers, NaN, infinities and huge
// values are outside every range), a destroyed object throws Error; what libopus
// answers about the DATA (a hostile or truncated packet, redundancy not compiled in)
// is a return code, not an exception. Buffers: any TypedArray or Buffer is read as
// bytes; a detached or empty view is length 0, never dereferenced.

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <napi.h>
#include <opus.h>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace {

// The largest packet, in bytes, on both sides: what the encoder may produce and the decoder (and the redundancy
// parser) take. Same number as the stand-alone codec (kOpusStandaloneMaxPacketBytes: 48 coded frames of 1275
// bytes plus framing); it used to be 4000 here.
constexpr size_t kMaxPacketBytes = 61440;
constexpr int kMaxFrameSamples = 5760;

// Deep redundancy bounds (the same numbers as the engine's stand-alone codec):
// the largest packet libopus accepts (48 coded frames of 1275 bytes plus
// framing), how far back one packet may reach, the most frames asked from one
// offer, and the largest frame (120 ms).
constexpr size_t kMaxOfferBytes = kMaxPacketBytes;
constexpr int kMaxRedundancyMs = 1000;
constexpr int kMaxRecoveredFrames = 16;
constexpr int kMaxFrameMs = 120;

enum class CtlKind { kNone, kGet, kSet, kReset };

CtlKind EncoderCtlKind(int r) {
  switch (r) {
    case OPUS_SET_APPLICATION_REQUEST: case OPUS_SET_BITRATE_REQUEST: case OPUS_SET_MAX_BANDWIDTH_REQUEST:
    case OPUS_SET_VBR_REQUEST: case OPUS_SET_BANDWIDTH_REQUEST: case OPUS_SET_COMPLEXITY_REQUEST:
    case OPUS_SET_INBAND_FEC_REQUEST: case OPUS_SET_PACKET_LOSS_PERC_REQUEST: case OPUS_SET_DTX_REQUEST:
    case OPUS_SET_VBR_CONSTRAINT_REQUEST: case OPUS_SET_FORCE_CHANNELS_REQUEST: case OPUS_SET_SIGNAL_REQUEST:
    case OPUS_SET_LSB_DEPTH_REQUEST: case OPUS_SET_EXPERT_FRAME_DURATION_REQUEST:
    case OPUS_SET_PREDICTION_DISABLED_REQUEST: case OPUS_SET_PHASE_INVERSION_DISABLED_REQUEST:
    case OPUS_SET_DRED_DURATION_REQUEST:
      return CtlKind::kSet;
    case OPUS_GET_APPLICATION_REQUEST: case OPUS_GET_BITRATE_REQUEST: case OPUS_GET_MAX_BANDWIDTH_REQUEST:
    case OPUS_GET_VBR_REQUEST: case OPUS_GET_BANDWIDTH_REQUEST: case OPUS_GET_COMPLEXITY_REQUEST:
    case OPUS_GET_INBAND_FEC_REQUEST: case OPUS_GET_PACKET_LOSS_PERC_REQUEST: case OPUS_GET_DTX_REQUEST:
    case OPUS_GET_VBR_CONSTRAINT_REQUEST: case OPUS_GET_FORCE_CHANNELS_REQUEST: case OPUS_GET_SIGNAL_REQUEST:
    case OPUS_GET_LOOKAHEAD_REQUEST: case OPUS_GET_SAMPLE_RATE_REQUEST: case OPUS_GET_LSB_DEPTH_REQUEST:
    case OPUS_GET_EXPERT_FRAME_DURATION_REQUEST: case OPUS_GET_PREDICTION_DISABLED_REQUEST:
    case OPUS_GET_PHASE_INVERSION_DISABLED_REQUEST: case OPUS_GET_IN_DTX_REQUEST:
    case OPUS_GET_DRED_DURATION_REQUEST:
      return CtlKind::kGet;
    case OPUS_RESET_STATE:
      return CtlKind::kReset;
    default:
      return CtlKind::kNone;
  }
}

bool EncoderValueOk(int r, int64_t v) {
  switch (r) {
    case OPUS_SET_APPLICATION_REQUEST:
      return v == OPUS_APPLICATION_VOIP || v == OPUS_APPLICATION_AUDIO || v == OPUS_APPLICATION_RESTRICTED_LOWDELAY;
    case OPUS_SET_BITRATE_REQUEST: return v == OPUS_AUTO || v == OPUS_BITRATE_MAX || (v >= 500 && v <= 1024000);
    case OPUS_SET_MAX_BANDWIDTH_REQUEST: return v >= OPUS_BANDWIDTH_NARROWBAND && v <= OPUS_BANDWIDTH_FULLBAND;
    case OPUS_SET_VBR_REQUEST: case OPUS_SET_DTX_REQUEST: case OPUS_SET_VBR_CONSTRAINT_REQUEST:
    case OPUS_SET_PREDICTION_DISABLED_REQUEST: case OPUS_SET_PHASE_INVERSION_DISABLED_REQUEST:
      return v == 0 || v == 1;
    case OPUS_SET_BANDWIDTH_REQUEST:
      return v == OPUS_AUTO || (v >= OPUS_BANDWIDTH_NARROWBAND && v <= OPUS_BANDWIDTH_FULLBAND);
    case OPUS_SET_COMPLEXITY_REQUEST: return v >= 0 && v <= 10;
    case OPUS_SET_INBAND_FEC_REQUEST: return v >= 0 && v <= 2;
    case OPUS_SET_PACKET_LOSS_PERC_REQUEST: return v >= 0 && v <= 100;
    case OPUS_SET_FORCE_CHANNELS_REQUEST: return v == OPUS_AUTO || v == 1 || v == 2;
    case OPUS_SET_SIGNAL_REQUEST: return v == OPUS_AUTO || v == OPUS_SIGNAL_VOICE || v == OPUS_SIGNAL_MUSIC;
    case OPUS_SET_LSB_DEPTH_REQUEST: return v >= 8 && v <= 24;
    case OPUS_SET_EXPERT_FRAME_DURATION_REQUEST: return v >= OPUS_FRAMESIZE_ARG && v <= OPUS_FRAMESIZE_120_MS;
    case OPUS_SET_DRED_DURATION_REQUEST: return v >= 0 && v <= 100;
    default: return false;
  }
}

CtlKind DecoderCtlKind(int r) {
  switch (r) {
    case OPUS_SET_COMPLEXITY_REQUEST: case OPUS_SET_GAIN_REQUEST: case OPUS_SET_PHASE_INVERSION_DISABLED_REQUEST:
      return CtlKind::kSet;
    case OPUS_GET_COMPLEXITY_REQUEST: case OPUS_GET_GAIN_REQUEST: case OPUS_GET_PHASE_INVERSION_DISABLED_REQUEST:
    case OPUS_GET_BANDWIDTH_REQUEST: case OPUS_GET_SAMPLE_RATE_REQUEST: case OPUS_GET_LAST_PACKET_DURATION_REQUEST:
    case OPUS_GET_PITCH_REQUEST:
      return CtlKind::kGet;
    case OPUS_RESET_STATE:
      return CtlKind::kReset;
    default:
      return CtlKind::kNone;
  }
}

bool DecoderValueOk(int r, int64_t v) {
  switch (r) {
    case OPUS_SET_COMPLEXITY_REQUEST: return v >= 0 && v <= 10;
    case OPUS_SET_GAIN_REQUEST: return v >= -32768 && v <= 32767;
    case OPUS_SET_PHASE_INVERSION_DISABLED_REQUEST: return v == 0 || v == 1;
    default: return false;
  }
}

// Arguments of the generic ctl. request: a JS number, else TypeError. value: absent (undefined / null) or a
// JS number, else TypeError. A number that is not an integer within int32 cannot name a request or a value:
// *bad is set and the caller answers OPUS_BAD_ARG. Returns false when a TypeError was thrown.
bool CtlArgs(const Napi::CallbackInfo& info, int* request, bool* has_value, int64_t* value, bool* bad) {
  Napi::Env env = info.Env();
  *bad = false;
  *has_value = false;
  *request = 0;
  *value = 0;
  if (info.Length() < 1 || !info[0].IsNumber()) {
    Napi::TypeError::New(env, "ctl(request[, value]): request must be a number").ThrowAsJavaScriptException();
    return false;
  }
  auto as_int32 = [](const Napi::Value& v, int64_t* out) {
    const double d = v.As<Napi::Number>().DoubleValue();
    if (!std::isfinite(d) || d != std::floor(d) || d < -2147483648.0 || d > 2147483647.0) return false;
    *out = static_cast<int64_t>(d);
    return true;
  };
  int64_t r = 0;
  if (!as_int32(info[0], &r)) *bad = true;
  *request = static_cast<int>(r);
  if (info.Length() >= 2 && !info[1].IsUndefined() && !info[1].IsNull()) {
    if (!info[1].IsNumber()) {
      Napi::TypeError::New(env, "ctl(request, value): value must be a number").ThrowAsJavaScriptException();
      return false;
    }
    *has_value = true;
    if (!as_int32(info[1], value)) *bad = true;
  }
  return true;
}

// An integer argument in [lo, hi]. On failure a TypeError (not a number) or a
// RangeError (NaN, infinity, fraction, or outside the range) is thrown and false
// returned. Only a real JS number is read; nothing here calls back into JS.
bool IntArg(const Napi::CallbackInfo& info, size_t i, const char* what,
            int64_t lo, int64_t hi, int64_t* out) {
  Napi::Env env = info.Env();
  if (info.Length() <= i || !info[i].IsNumber()) {
    Napi::TypeError::New(env, std::string(what) + ": expected a number")
        .ThrowAsJavaScriptException();
    return false;
  }
  const double d = info[i].As<Napi::Number>().DoubleValue();
  if (!std::isfinite(d) || d != std::floor(d) || d < static_cast<double>(lo) ||
      d > static_cast<double>(hi)) {
    Napi::RangeError::New(env, std::string(what) + ": out of range")
        .ThrowAsJavaScriptException();
    return false;
  }
  *out = static_cast<int64_t>(d);
  return true;
}

// The bytes of a TypedArray / Buffer argument (whatever its element type: the
// byte view is used), for EVERY method that takes a buffer. The pointer comes
// from the typed array itself (already at its byte offset, n bytes long); a view
// on a SharedArrayBuffer is refused with a TypeError (its bytes can change under
// the call, and the plain ArrayBuffer accessors do not serve it); a detached or
// empty view gives len 0 and data nullptr.
bool BytesArg(const Napi::CallbackInfo& info, size_t i, const char* what,
              const uint8_t** data, size_t* len) {
  Napi::Env env = info.Env();
  *data = nullptr;
  *len = 0;
  if (info.Length() <= i || !info[i].IsTypedArray()) {
    Napi::TypeError::New(env, std::string(what) + ": expected a TypedArray or Buffer")
        .ThrowAsJavaScriptException();
    return false;
  }
  Napi::TypedArray ta = info[i].As<Napi::TypedArray>();
  napi_typedarray_type type;
  size_t elements = 0, byte_offset = 0;
  void* raw = nullptr;
  napi_value ab = nullptr;
  if (napi_get_typedarray_info(env, ta, &type, &elements, &raw, &ab, &byte_offset) != napi_ok) {
    Napi::TypeError::New(env, std::string(what) + ": the view cannot be read").ThrowAsJavaScriptException();
    return false;
  }
  bool plain = false;
  if (ab == nullptr || napi_is_arraybuffer(env, ab, &plain) != napi_ok || !plain) {
    Napi::TypeError::New(env, std::string(what) + ": a view on a SharedArrayBuffer is not accepted")
        .ThrowAsJavaScriptException();
    return false;
  }
  const size_t n = elements * ta.ElementSize();
  if (raw == nullptr || n == 0) {
    return true;
  }
  *data = static_cast<const uint8_t*>(raw);
  *len = n;
  return true;
}

const char* OpusErrText(int err) {
  const char* s = opus_strerror(err);
  return s ? s : "unknown opus error";
}

class Encoder : public Napi::ObjectWrap<Encoder> {
 public:
  static Napi::Function Init(Napi::Env env) {
    return DefineClass(env, "Encoder", {
      InstanceMethod("encode", &Encoder::Encode),
      InstanceMethod("ctl", &Encoder::Ctl),
      InstanceMethod("reset", &Encoder::Reset),
      InstanceMethod("setRedundancy", &Encoder::SetRedundancy),
      InstanceMethod("getRedundancy", &Encoder::GetRedundancy),
    });
  }

  explicit Encoder(const Napi::CallbackInfo& info) : Napi::ObjectWrap<Encoder>(info) {
    Napi::Env env = info.Env();
    int sample_rate = 48000;
    int channels = 1;
    int application = OPUS_APPLICATION_VOIP;

    if (info.Length() > 0 && info[0].IsObject()) {
      Napi::Object o = info[0].As<Napi::Object>();
      if (o.Has("sample_rate")) sample_rate = o.Get("sample_rate").ToNumber().Int32Value();
      if (o.Has("channels")) channels = o.Get("channels").ToNumber().Int32Value();
      if (o.Has("application")) {
        std::string a = o.Get("application").ToString().Utf8Value();
        if (a == "audio") application = OPUS_APPLICATION_AUDIO;
        else if (a == "restricted_lowdelay") application = OPUS_APPLICATION_RESTRICTED_LOWDELAY;
        else application = OPUS_APPLICATION_VOIP;
      }
    }

    int err = OPUS_OK;
    enc_ = opus_encoder_create(sample_rate, channels, application, &err);
    if (err != OPUS_OK || enc_ == nullptr) {
      Napi::Error::New(env, std::string("opus_encoder_create: ") + OpusErrText(err))
          .ThrowAsJavaScriptException();
      return;
    }
    channels_ = channels;
  }

  ~Encoder() override {
    if (enc_) { opus_encoder_destroy(enc_); enc_ = nullptr; }
  }

 private:
  Napi::Value Encode(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (!enc_) {
      Napi::Error::New(env, "encoder is destroyed").ThrowAsJavaScriptException();
      return env.Undefined();
    }
    if (info.Length() < 1 || !info[0].IsTypedArray()) {
      Napi::TypeError::New(env, "encode(pcm): expected a TypedArray of Int16 samples")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    const uint8_t* bytes = nullptr;
    size_t blen = 0;
    if (!BytesArg(info, 0, "encode(pcm)", &bytes, &blen)) return env.Undefined();
    // The samples are copied into an aligned array of exactly the frame that is read: whatever the
    // element type or byte offset of the view, libopus never sees a misaligned or out-of-range pointer.
    const size_t frame = blen / sizeof(opus_int16) / static_cast<size_t>(channels_);
    if (frame == 0 || frame > static_cast<size_t>(kMaxFrameSamples)) {
      Napi::Error::New(env, std::string("opus_encode: ") + OpusErrText(OPUS_BAD_ARG))
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    const int frame_size = static_cast<int>(frame);
    std::vector<opus_int16> pcm(frame * static_cast<size_t>(channels_));
    std::memcpy(pcm.data(), bytes, pcm.size() * sizeof(opus_int16));

    std::vector<unsigned char> out(kMaxPacketBytes);
    const int n = opus_encode(enc_, pcm.data(), frame_size, out.data(), static_cast<opus_int32>(out.size()));
    if (n < 0) {
      Napi::Error::New(env, std::string("opus_encode: ") + OpusErrText(n))
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    return Napi::Buffer<uint8_t>::Copy(env, out.data(), static_cast<size_t>(n));
  }

  Napi::Value Ctl(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (!enc_) {
      Napi::Error::New(env, "encoder is destroyed").ThrowAsJavaScriptException();
      return env.Undefined();
    }
    int request = 0;
    bool has_value = false, bad = false;
    int64_t value = 0;
    if (!CtlArgs(info, &request, &has_value, &value, &bad)) return env.Undefined();
    if (bad) return Napi::Number::New(env, OPUS_BAD_ARG);
    switch (EncoderCtlKind(request)) {
      case CtlKind::kSet:
        if (!has_value || !EncoderValueOk(request, value)) return Napi::Number::New(env, OPUS_BAD_ARG);
        return Napi::Number::New(env, opus_encoder_ctl(enc_, request, static_cast<opus_int32>(value)));
      case CtlKind::kGet: {
        if (has_value) return Napi::Number::New(env, OPUS_BAD_ARG);
        opus_int32 out = 0;
        const int err = opus_encoder_ctl(enc_, request, &out);
        if (err != OPUS_OK) {
          Napi::Error::New(env, std::string("opus_encoder_ctl get: ") + OpusErrText(err))
              .ThrowAsJavaScriptException();
          return env.Undefined();
        }
        return Napi::Number::New(env, out);
      }
      case CtlKind::kReset:
        if (has_value) return Napi::Number::New(env, OPUS_BAD_ARG);
        return Napi::Number::New(env, opus_encoder_ctl(enc_, OPUS_RESET_STATE));
      default:
        return Napi::Number::New(env, OPUS_BAD_ARG);
    }
  }

  Napi::Value Reset(const Napi::CallbackInfo& info) {
    if (enc_) opus_encoder_ctl(enc_, OPUS_RESET_STATE);
    return info.Env().Undefined();
  }

  // Deep redundancy duration, units of 10 ms, 0..100 (0 = off). Returns the libopus
  // code (0 ok, -5 when deep redundancy is not compiled in); a value outside 0..100
  // or not a number throws.
  Napi::Value SetRedundancy(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (!enc_) {
      Napi::Error::New(env, "encoder is destroyed").ThrowAsJavaScriptException();
      return env.Undefined();
    }
    int64_t units = 0;
    if (!IntArg(info, 0, "setRedundancy(units)", 0, 100, &units)) return env.Undefined();
    return Napi::Number::New(
        env, opus_encoder_ctl(enc_, OPUS_SET_DRED_DURATION(static_cast<opus_int32>(units))));
  }

  Napi::Value GetRedundancy(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (!enc_) {
      Napi::Error::New(env, "encoder is destroyed").ThrowAsJavaScriptException();
      return env.Undefined();
    }
    opus_int32 v = 0;
    const int err = opus_encoder_ctl(enc_, OPUS_GET_DRED_DURATION(&v));
    if (err != OPUS_OK) {
      Napi::Error::New(env, std::string("getRedundancy: ") + OpusErrText(err))
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    return Napi::Number::New(env, v);
  }

  OpusEncoder* enc_ = nullptr;
  int channels_ = 1;
};

// Clamp to libopus's own valid complexity range so a bad caller value cannot
// reach opus_decoder_ctl as an out-of-range request (OPUS_BAD_ARG either way,
// but clamped here reads as "which complexity did you mean" instead of a ctl
// error from three layers down).
int ClampComplexity(int v) {
  if (v < 0) return 0;
  if (v > 10) return 10;
  return v;
}

class Decoder : public Napi::ObjectWrap<Decoder> {
 public:
  static Napi::Function Init(Napi::Env env) {
    return DefineClass(env, "Decoder", {
      InstanceMethod("decode", &Decoder::Decode),
      InstanceMethod("decodePlc", &Decoder::DecodePlc),
      InstanceMethod("decodeFec", &Decoder::DecodeFec),
      InstanceMethod("ctl", &Decoder::Ctl),
      InstanceMethod("reset", &Decoder::Reset),
      InstanceMethod("offerRedundancy", &Decoder::OfferRedundancy),
      InstanceMethod("recoverableFrames", &Decoder::RecoverableFrames),
      InstanceMethod("decodeRecovered", &Decoder::DecodeRecovered),
      InstanceMethod("clearRedundancy", &Decoder::ClearRedundancy),
    });
  }

  explicit Decoder(const Napi::CallbackInfo& info) : Napi::ObjectWrap<Decoder>(info) {
    Napi::Env env = info.Env();
    int sample_rate = 48000;
    int channels = 1;
    // Default 5 — deep PLC only, identical to the private repo's hardcoded
    // value, so a caller that does not know about OSCE gets the exact same
    // behavior it would from that addon. A caller that DOES know can pass
    // 6 (LACE) or 7 (NoLACE) to engage OSCE.
    int complexity = 5;
    if (info.Length() > 0 && info[0].IsObject()) {
      Napi::Object o = info[0].As<Napi::Object>();
      if (o.Has("sample_rate")) sample_rate = o.Get("sample_rate").ToNumber().Int32Value();
      if (o.Has("channels")) channels = o.Get("channels").ToNumber().Int32Value();
      if (o.Has("complexity")) complexity = o.Get("complexity").ToNumber().Int32Value();
    }

    int err = OPUS_OK;
    dec_ = opus_decoder_create(sample_rate, channels, &err);
    if (err != OPUS_OK || dec_ == nullptr) {
      Napi::Error::New(env, std::string("opus_decoder_create: ") + OpusErrText(err))
          .ThrowAsJavaScriptException();
      return;
    }
    channels_ = channels;
    sample_rate_ = sample_rate;
    initial_complexity_ = ClampComplexity(complexity);

    // Failure is remembered, not thrown — see the private repo's identical
    // rationale. `deepPlcEnabled`/complexity readback surfaces the outcome.
    deep_plc_err_ = opus_decoder_ctl(dec_, OPUS_SET_COMPLEXITY(initial_complexity_));

    // Deep redundancy state: the parser and the parsed packet (reused for every
    // offer). Only when compiled in. A failure here is remembered (the methods then
    // answer with a code), not thrown: the decoder itself is fine.
    if (opus_dred_get_size() > 0) {
      int e = OPUS_OK;
      dred_dec_ = opus_dred_decoder_create(&e);
      if (dred_dec_ && e == OPUS_OK) {
        dred_ = opus_dred_alloc(&e);
      }
      if (!dred_dec_ || !dred_ || e != OPUS_OK) {
        FreeDred();
      }
    }
  }

  ~Decoder() override {
    FreeDred();
    if (dec_) { opus_decoder_destroy(dec_); dec_ = nullptr; }
  }

 private:
  Napi::Value Decode(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (!dec_) {
      Napi::Error::New(env, "decoder is destroyed").ThrowAsJavaScriptException();
      return env.Undefined();
    }
    if (info.Length() < 1 || !info[0].IsTypedArray()) {
      Napi::TypeError::New(env, "decode(packet): expected a TypedArray")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    const uint8_t* data = nullptr;
    size_t dlen = 0;
    if (!BytesArg(info, 0, "decode(packet)", &data, &dlen)) return env.Undefined();
    if (dlen > kMaxPacketBytes) {
      Napi::RangeError::New(env, "decode(packet): longer than the largest packet (61440 bytes)")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    const opus_int32 len = static_cast<opus_int32>(dlen);

    std::vector<opus_int16> pcm(static_cast<size_t>(kMaxFrameSamples) * channels_);
    const int samples = opus_decode(dec_, data, len, pcm.data(), kMaxFrameSamples, 0);
    if (samples < 0) {
      Napi::Error::New(env, std::string("opus_decode: ") + OpusErrText(samples))
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    return Napi::Buffer<uint8_t>::Copy(
        env, reinterpret_cast<const uint8_t*>(pcm.data()),
        static_cast<size_t>(samples) * channels_ * sizeof(opus_int16));
  }

  Napi::Value DecodePlc(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (!dec_) {
      Napi::Error::New(env, "decoder is destroyed").ThrowAsJavaScriptException();
      return env.Undefined();
    }
    int frame_size = 960;
    if (info.Length() >= 1 && info[0].IsNumber()) {
      frame_size = info[0].As<Napi::Number>().Int32Value();
    }
    if (frame_size <= 0 || frame_size > kMaxFrameSamples) {
      Napi::RangeError::New(env, "decodePlc(frameSize): out of range")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    std::vector<opus_int16> pcm(static_cast<size_t>(frame_size) * channels_);
    const int samples = opus_decode(dec_, nullptr, 0, pcm.data(), frame_size, 0);
    if (samples < 0) {
      Napi::Error::New(env, std::string("opus_decode(PLC): ") + OpusErrText(samples))
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    return Napi::Buffer<uint8_t>::Copy(
        env, reinterpret_cast<const uint8_t*>(pcm.data()),
        static_cast<size_t>(samples) * channels_ * sizeof(opus_int16));
  }

  Napi::Value DecodeFec(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (!dec_) {
      Napi::Error::New(env, "decoder is destroyed").ThrowAsJavaScriptException();
      return env.Undefined();
    }
    if (info.Length() < 1 || !info[0].IsTypedArray()) {
      Napi::TypeError::New(env, "decodeFec(packet, frameSize): expected a TypedArray")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    const uint8_t* data = nullptr;
    size_t dlen = 0;
    if (!BytesArg(info, 0, "decodeFec(packet, frameSize)", &data, &dlen)) return env.Undefined();
    if (dlen > kMaxPacketBytes) {
      Napi::RangeError::New(env, "decodeFec(packet, frameSize): longer than the largest packet (61440 bytes)")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    const opus_int32 len = static_cast<opus_int32>(dlen);

    int frame_size = 960;
    if (info.Length() >= 2 && info[1].IsNumber()) {
      frame_size = info[1].As<Napi::Number>().Int32Value();
    }
    if (frame_size <= 0 || frame_size > kMaxFrameSamples) {
      Napi::RangeError::New(env, "decodeFec(packet, frameSize): frameSize out of range")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    std::vector<opus_int16> pcm(static_cast<size_t>(frame_size) * channels_);
    const int samples = opus_decode(dec_, data, len, pcm.data(), frame_size, 1);
    if (samples < 0) {
      Napi::Error::New(env, std::string("opus_decode(FEC): ") + OpusErrText(samples))
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    return Napi::Buffer<uint8_t>::Copy(
        env, reinterpret_cast<const uint8_t*>(pcm.data()),
        static_cast<size_t>(samples) * channels_ * sizeof(opus_int16));
  }

  Napi::Value Ctl(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (!dec_) {
      Napi::Error::New(env, "decoder is destroyed").ThrowAsJavaScriptException();
      return env.Undefined();
    }
    int request = 0;
    bool has_value = false, bad = false;
    int64_t value = 0;
    if (!CtlArgs(info, &request, &has_value, &value, &bad)) return env.Undefined();
    if (bad) return Napi::Number::New(env, OPUS_BAD_ARG);
    switch (DecoderCtlKind(request)) {
      case CtlKind::kSet:
        if (!has_value || !DecoderValueOk(request, value)) return Napi::Number::New(env, OPUS_BAD_ARG);
        {
          const int err = opus_decoder_ctl(dec_, request, static_cast<opus_int32>(value));
          return Napi::Number::New(env, err);
        }
      case CtlKind::kGet: {
        if (has_value) return Napi::Number::New(env, OPUS_BAD_ARG);
        opus_int32 out = 0;
        const int err = opus_decoder_ctl(dec_, request, &out);
        if (err != OPUS_OK) {
          Napi::Error::New(env, std::string("opus_decoder_ctl get: ") + OpusErrText(err))
              .ThrowAsJavaScriptException();
          return env.Undefined();
        }
        return Napi::Number::New(env, out);
      }
      case CtlKind::kReset:
        if (has_value) return Napi::Number::New(env, OPUS_BAD_ARG);
        Reset(info);  // the same reset as reset(): offer forgotten, construction complexity re-armed
        return Napi::Number::New(env, OPUS_OK);
      default:
        return Napi::Number::New(env, OPUS_BAD_ARG);
    }
  }

  // ---- deep redundancy -------------------------------------------------------

  void FreeDred() {
    if (dred_) { opus_dred_free(dred_); dred_ = nullptr; }
    if (dred_dec_) { opus_dred_decoder_destroy(dred_dec_); dred_dec_ = nullptr; }
    ForgetOffer();
  }

  void ForgetOffer() {
    reach_samples_ = 0;
    processed_ = false;
    process_failed_ = false;
  }

  int MaxFrameSamples() const { return sample_rate_ / 1000 * kMaxFrameMs; }

  // Offers a packet that arrived. Returns how many samples before the start of that
  // packet its redundancy reaches (0 if it carries none), or a negative libopus code:
  // -1 for an empty / oversized packet, -5 when deep redundancy is not compiled in or
  // could not be set up. Replaces the previous offer. Parse only (no neural pass).
  Napi::Value OfferRedundancy(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (!dec_) {
      Napi::Error::New(env, "decoder is destroyed").ThrowAsJavaScriptException();
      return env.Undefined();
    }
    const uint8_t* data = nullptr;
    size_t len = 0;
    if (!BytesArg(info, 0, "offerRedundancy(packet)", &data, &len)) return env.Undefined();
    ForgetOffer();
    if (!dred_dec_ || !dred_) return Napi::Number::New(env, OPUS_UNIMPLEMENTED);
    if (data == nullptr || len == 0 || len > kMaxOfferBytes) {
      return Napi::Number::New(env, OPUS_BAD_ARG);
    }
    const int max_samples = sample_rate_ / 1000 * kMaxRedundancyMs;
    int dred_end = 0;
    const int available =
        opus_dred_parse(dred_dec_, dred_, data, static_cast<opus_int32>(len),
                        max_samples, sample_rate_, &dred_end, /*defer_processing=*/1);
    if (available < 0) return Napi::Number::New(env, available);
    reach_samples_ = available < max_samples ? available : max_samples;
    return Napi::Number::New(env, reach_samples_);
  }

  // Whole frames of frameSize samples per channel the last offer can recover, at most
  // 16. 0 when nothing is offered, it carries none, or frameSize is not a usable size
  // (not throwing for a number; a non-number is a TypeError).
  Napi::Value RecoverableFrames(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 1 || !info[0].IsNumber()) {
      Napi::TypeError::New(env, "recoverableFrames(frameSize): expected a number")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    const double d = info[0].As<Napi::Number>().DoubleValue();
    if (!dec_ || !std::isfinite(d) || d != std::floor(d) || d < 1 ||
        d > static_cast<double>(MaxFrameSamples())) {
      return Napi::Number::New(env, 0);
    }
    const int frame_size = static_cast<int>(d);
    int n = reach_samples_ / frame_size;
    if (n > kMaxRecoveredFrames) n = kMaxRecoveredFrames;
    return Napi::Number::New(env, n);
  }

  // PCM (Int16, little endian, interleaved, like decode()) of the frame that lies
  // `distance` frames before the offered packet (1 = the frame just before it).
  // Valid for 1 <= distance <= recoverableFrames(frameSize); anything else throws.
  // The first call after an offer runs the neural pass (once per offered packet);
  // if that fails, this and the later calls for the same offer throw. Recover the
  // oldest missing frame first (largest distance), then decode the offered packet:
  // recovered frames move the decoder state the way concealment does.
  Napi::Value DecodeRecovered(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (!dec_) {
      Napi::Error::New(env, "decoder is destroyed").ThrowAsJavaScriptException();
      return env.Undefined();
    }
    int64_t distance = 0, frame_size = 0;
    if (!IntArg(info, 0, "decodeRecovered(distance, frameSize): distance", 1,
                kMaxRecoveredFrames, &distance)) {
      return env.Undefined();
    }
    if (!IntArg(info, 1, "decodeRecovered(distance, frameSize): frameSize", 1,
                MaxFrameSamples(), &frame_size)) {
      return env.Undefined();
    }
    if (!dred_dec_ || !dred_) {
      Napi::Error::New(env, "decodeRecovered: deep redundancy is not available in this build")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    const int64_t offset = distance * frame_size;
    if (reach_samples_ <= 0 || offset > reach_samples_) {
      Napi::RangeError::New(env,
                            "decodeRecovered: the offered packet does not cover that frame")
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    if (!processed_) {
      if (process_failed_ ||
          opus_dred_process(dred_dec_, dred_, dred_) != OPUS_OK) {
        process_failed_ = true;
        Napi::Error::New(env, "decodeRecovered: the neural pass failed for this offer")
            .ThrowAsJavaScriptException();
        return env.Undefined();
      }
      processed_ = true;
    }
    std::vector<opus_int16> pcm(static_cast<size_t>(frame_size) * channels_);
    const int samples = opus_decoder_dred_decode(
        dec_, dred_, static_cast<opus_int32>(offset), pcm.data(),
        static_cast<opus_int32>(frame_size));
    if (samples < 0 || samples > frame_size) {
      Napi::Error::New(env, std::string("opus_decoder_dred_decode: ") +
                                OpusErrText(samples < 0 ? samples : OPUS_INTERNAL_ERROR))
          .ThrowAsJavaScriptException();
      return env.Undefined();
    }
    return Napi::Buffer<uint8_t>::Copy(
        env, reinterpret_cast<const uint8_t*>(pcm.data()),
        static_cast<size_t>(samples) * channels_ * sizeof(opus_int16));
  }

  Napi::Value ClearRedundancy(const Napi::CallbackInfo& info) {
    ForgetOffer();
    return info.Env().Undefined();
  }

  Napi::Value Reset(const Napi::CallbackInfo& info) {
    if (dec_) {
      ForgetOffer();
      opus_decoder_ctl(dec_, OPUS_RESET_STATE);
      // Re-arm the complexity this instance was CONSTRUCTED with, not a
      // hardcoded constant — a caller running at complexity 7 (NoLACE) whose
      // decoder resets mid-call must not silently drop back to plain deep
      // PLC. See the file header for why this differs from the private
      // repo's Reset(), which only ever had one value to restore.
      deep_plc_err_ = opus_decoder_ctl(dec_, OPUS_SET_COMPLEXITY(initial_complexity_));
    }
    return info.Env().Undefined();
  }

 public:
  int deep_plc_err_ = OPUS_OK;

 private:
  OpusDecoder* dec_ = nullptr;
  int channels_ = 1;
  int sample_rate_ = 48000;
  int initial_complexity_ = 5;
  // Deep redundancy: the parser, the parsed packet, what the last offer reaches.
  OpusDREDDecoder* dred_dec_ = nullptr;
  OpusDRED* dred_ = nullptr;
  int reach_samples_ = 0;   // 0 = nothing offered / nothing in it
  bool processed_ = false;  // the neural pass ran for this offer
  bool process_failed_ = false;
};

#if defined(OPUS_HAVE_RTCD) && defined(OPUS_X86_MAY_HAVE_AVX2)
extern "C" int opus_select_arch(void);  // celt/x86/x86cpu.c: 0 C, 1 SSE, 2 SSE2, 3 SSE4.1, 4 AVX2
#endif

// Reports what the BINARY can do, not what the source says it should — same
// philosophy as the private repo's BuildInfo(), extended with `osceCompiled`.
Napi::Value BuildInfo(const Napi::CallbackInfo& info) {
  Napi::Env env = info.Env();
  Napi::Object o = Napi::Object::New(env);
  o.Set("version", Napi::String::New(env, opus_get_version_string()));
#if defined(OPUS_HAVE_RTCD) && defined(OPUS_X86_MAY_HAVE_AVX2)
  o.Set("x86Arch", Napi::Number::New(env, opus_select_arch()));
#endif
#ifdef ENABLE_DEEP_PLC
  o.Set("deepPlcCompiled", Napi::Boolean::New(env, true));
#else
  o.Set("deepPlcCompiled", Napi::Boolean::New(env, false));
#endif
#ifdef ENABLE_OSCE
  o.Set("osceCompiled", Napi::Boolean::New(env, true));
#else
  o.Set("osceCompiled", Napi::Boolean::New(env, false));
#endif
  // Deep redundancy, asked of the linked library (0 = not compiled in), and the name
  // of the CPU kernel set chosen at run time ("c" when there is no run-time dispatch).
  o.Set("redundancyCompiled", Napi::Boolean::New(env, opus_dred_get_size() > 0));
#if defined(OPUS_HAVE_RTCD) && defined(OPUS_X86_MAY_HAVE_AVX2)
  {
    static const char* const kNames[] = {"c", "sse", "sse2", "sse4.1", "avx2"};
    const int a = opus_select_arch();
    o.Set("kernel", Napi::String::New(env, (a >= 0 && a < 5) ? kNames[a] : "unknown"));
  }
#else
  o.Set("kernel", Napi::String::New(env, "c"));
#endif

  int err = OPUS_OK;
  OpusDecoder* d = opus_decoder_create(48000, 1, &err);
  bool accepts5 = false, accepts6 = false, accepts7 = false;
  if (err == OPUS_OK && d) {
    accepts5 = (opus_decoder_ctl(d, OPUS_SET_COMPLEXITY(5)) == OPUS_OK);
    accepts6 = (opus_decoder_ctl(d, OPUS_SET_COMPLEXITY(6)) == OPUS_OK);
    accepts7 = (opus_decoder_ctl(d, OPUS_SET_COMPLEXITY(7)) == OPUS_OK);
    opus_decoder_destroy(d);
  }
  o.Set("decoderAcceptsComplexity", Napi::Boolean::New(env, accepts5));
  // Accepting the ctl call is necessary but not sufficient proof OSCE ran —
  // libopus accepts 6/7 as plain valid complexity values even without OSCE
  // compiled (it just runs classic PLC at that complexity). osceCompiled
  // (compile-time) is the authoritative signal; this is a live sanity check
  // that the two do not disagree.
  o.Set("decoderAcceptsOsceComplexity", Napi::Boolean::New(env, accepts6 && accepts7));
  return o;
}

Napi::Object InitAll(Napi::Env env, Napi::Object exports) {
  exports.Set("Encoder", Encoder::Init(env));
  exports.Set("Decoder", Decoder::Init(env));
  exports.Set("buildInfo", Napi::Function::New(env, BuildInfo));
  return exports;
}

}  // namespace

NODE_API_MODULE(qaudion_opus, InitAll)
