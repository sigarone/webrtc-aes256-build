# Stand-alone Opus codec: interface for the embedding application

Patch P27. One libopus per process: the application encodes and decodes its own Opus frames
(frames it sends over its own channel, not the calls) with the same library build the calls use
(60 ms SILK bit-budget fix, ARM dot-product/NEON kernels, deep packet loss concealment, deep
redundancy), and ships no second copy.

The codec objects keep state of their own and call raw libopus. They read none of the
process-wide settings of the call codec (`PeerConnectionFactory.setOpusDredDuration` and the
other engine tuning setters) and change none. Settings made on one of these objects never reach a call,
and the call settings never reach these objects. There are no static buffers; objects are
independent of each other.

## Rules that apply to every call

- Results: `>= 0` success (bytes for encode, samples per channel for decode, a count or a reach
  for the redundancy calls), `< 0` a libopus code. The per-frame calls and the setters never
  throw and never allocate. What can throw: on Android the two factory methods and the four build
  queries of `StandaloneOpus` (`version`, `buildInfo`, `isDeepPlcCompiled`,
  `isRedundancyCompiled`), all with `StandaloneOpusException` and only when the native library is
  not loaded or an object cannot be built; on iOS nothing throws (initialisers return `nil` with an
  `NSError`, the build queries are always available).
- After `close()` (Android): every call returns `-6`, except `recoverableFrames`, which returns
  `0`, and `clearRedundancy`, which does nothing.
- Codes: `-1` bad argument (also: a size or a distance outside what is allowed, a null or too
  short buffer), `-2` buffer too small, `-3` internal error, `-4` invalid packet, `-5` not
  implemented (the control is not allowed, or the feature is not compiled in), `-6` invalid
  state (object closed, or it has no encoder / no decoder), `-7` allocation failed.
- Creation fails loudly: a refused rate, channel count or application, a missing library, or a
  required feature that is not built in gives an exception (Android) or `nil` with an `NSError`
  (iOS). No object exists then, so audio is never passed through silently.
- Threading: one thread at a time per object. An encoder and a decoder are separate objects and
  may be used from different threads. On Android a per-object lock makes `close()` from another
  thread safe; on iOS the calls of one object are serialised by a lock.
- Buffers: plain arrays (Android `short[]`/`byte[]`, iOS raw pointers). Input is copied in and
  output copied out; nothing is retained after a call returns, so a decoded frame can be kept by the
  caller (for example in a jitter buffer) and arrays can be reused at once. No direct buffers.
- Hostile or truncated packets return a code; they never read or write outside the arrays.
- Limits: a packet (input of `decode` and `offerRedundancy`) and the encoder's output buffer
  (`maxBytes`) are at most 61440 bytes, the same number everywhere (`MAX_PACKET_BYTES`,
  `MAX_ENCODE_BYTES`, `RTCStandaloneOpusMaxPacketBytes`, `RTCStandaloneOpusMaxEncodeBytes`, and
  the core's `kOpusStandaloneMaxPacketBytes`). It is what libopus can be handed: 48 coded frames
  of 1275 bytes plus framing. A packet is not one frame: at high bit rates the encoder emits
  packets with several coded frames (60 ms at 300 kbit/s CBR is 2250 bytes), and the decoder takes
  them. A frame is at most 120 ms; a redundancy offer reaches back at most 1000 ms
  (`MAX_REDUNDANCY_MS`); at most 16 frames can be recovered from one offer whatever the frame
  size. Rates 8000, 12000, 16000, 24000, 48000; channels 1 or 2. Input over a limit returns `-1`
  and nothing is read or written.
- Cost: `encode`, `decode`, `conceal` are the audio path (one frame of codec work). The setters,
  getters, `offerRedundancy` (a parse, no neural network) and `recoverableFrames` are cheap.
  `decodeRecovered` is the expensive call: the first one after an offer runs the neural pass once
  for that packet, each call then decodes one frame (0.6 to 1.1 ms per recovered frame on free
  phone cores in the phone bench of the redundancy work; not measured separately for this
  interface). Deep concealment (`conceal` at decoder complexity 5 or more) costs about the same
  per frame. Run them where a few milliseconds are acceptable.

## Android: package `org.webrtc`

Load: `PeerConnectionFactory.initialize(...)` loads the native library, or call
`StandaloneOpus.loadNativeLibrary()` (idempotent, any thread) before the first object.
Without the library, the factory methods and the build queries throw `StandaloneOpusException`
(code `-6`).

Lifetime: call `close()` when an object is done. There is no finalizer and no `Cleaner`, on
purpose: a GC-driven free could run while a call is in flight on another thread. An object that is
dropped without `close()` leaks its native state (about 85 KB of scratch buffers, 61440 bytes for a packet and up to 23 KB for a frame, plus the
codec's own state).

Keep rules for an app that shrinks with R8 or ProGuard. The AAR carries no consumer rules for this
interface (it has none at all), so the app needs these, which keep the class and native method names
the JNI symbols are bound to and the constructor the exception is built with:

```
-keepclasseswithmembernames,includedescriptorclasses class org.webrtc.StandaloneOpus* {
    native <methods>;
}
-keep class org.webrtc.StandaloneOpusException { <init>(int, java.lang.String); }
```

Not tested with R8 here; the library's own symbols are bound by name (`Java_org_webrtc_StandaloneOpus*`,
19 of them, checked in the AAR by gate G13).

```java
final class StandaloneOpus {                        // constants and queries
  static void    loadNativeLibrary();
  static boolean isNativeLibraryLoaded();
  static String  version();                         // "libopus 1.6.1"
  static String  buildInfo();                       // "lib=... deep_plc=0|1 redundancy=0|1 arch=N kernel=NAME"
  static boolean isDeepPlcCompiled();
  static boolean isRedundancyCompiled();
  // ERROR_*, APPLICATION_*, OPTION_REQUIRE_REDUNDANCY, CTL_*, AUTO, SIGNAL_*, BANDWIDTH_*,
  // FRAME_DURATION_*, MAX_PACKET_BYTES, MAX_ENCODE_BYTES, MAX_FRAME_MS, MAX_REDUNDANCY_MS,
  // MAX_RECOVERED_FRAMES, CTL_DEC_*: int constants, libopus values
}

class StandaloneOpusException extends RuntimeException { int code(); }

final class StandaloneOpusEncoder implements AutoCloseable {
  static StandaloneOpusEncoder create(int sampleRateHz, int channels, int application, int options);
  int  sampleRateHz();   int channels();
  int  encode(short[] pcm, int pcmOffset, int frameSize, byte[] out, int outOffset, int maxBytes);
  int  setCtl(int request, int value);               // StandaloneOpus.CTL_SET_*
  int  getCtl(int request, int[] value);             // StandaloneOpus.CTL_GET_*, value[0]
  int  setBitrate(int bitsPerSecond);
  int  setVbr(boolean enabled);
  int  setVbrConstraint(boolean enabled);
  int  setComplexity(int complexity);
  int  setInbandFec(boolean enabled);
  int  setPacketLossPercent(int percent);
  int  setDtx(boolean enabled);
  int  setBandwidth(int bandwidth);
  int  setMaxBandwidth(int bandwidth);
  int  setSignal(int signal);
  int  setLsbDepth(int bits);
  int  setExpertFrameDuration(int duration);
  int  setDredDuration(int units10ms);               // 0..100, 0 = off; -5 when not built in
  int  reset();
  void close();                                      // idempotent
}

final class StandaloneOpusDecoder implements AutoCloseable {
  static StandaloneOpusDecoder create(int sampleRateHz, int channels, int options);
  int  sampleRateHz();   int channels();
  int  decode(byte[] data, int offset, int length, short[] pcm, int pcmOffset, int frameSize, boolean fec);
  int  conceal(short[] pcm, int pcmOffset, int frameSize);
  int  offerRedundancy(byte[] data, int offset, int length);
  int  recoverableFrames(int frameSize);
  int  decodeRecovered(int distanceFrames, int frameSize, short[] pcm, int pcmOffset);
  void clearRedundancy();
  int  setCtl(int request, int value);               // CTL_DEC_SET_COMPLEXITY, _GAIN, _PHASE_INVERSION_DISABLED
  int  getCtl(int request, int[] value);             // CTL_DEC_GET_*, value[0]
  int  setComplexity(int complexity);                // 5 or more: deep concealment (when built in)
  int  reset();                                      // also forgets the offer; settings kept
  void close();
}
```

## iOS: framework header `RTCStandaloneOpus.h`

```objc
@interface RTCStandaloneOpus : NSObject
+ (NSString *)libraryVersion;   + (NSString *)buildInfo;   // not +version: NSObject has that one
+ (BOOL)isDeepPlcCompiled;   + (BOOL)isRedundancyCompiled;
@end

@interface RTCStandaloneOpusEncoder : NSObject
- (nullable instancetype)initWithSampleRate:(int)sampleRateHz channels:(int)channels
                                application:(int)application options:(NSUInteger)options
                                      error:(NSError **)error;      // error.code = libopus code
@property(readonly) int sampleRateHz;  @property(readonly) int channels;
- (int)encode:(const int16_t *)pcm frameSize:(int)frameSize out:(uint8_t *)out maxBytes:(int)maxBytes;
- (int)setControl:(int)request value:(int32_t)value;   // RTCStandaloneOpusControlSet*
- (int)getControl:(int)request value:(int32_t *)value; // RTCStandaloneOpusControlGet*
- (int)setBitrate:(int)v;  - (int)setVbr:(BOOL)v;  - (int)setVbrConstraint:(BOOL)v;
- (int)setComplexity:(int)v;  - (int)setInbandFec:(BOOL)v;  - (int)setPacketLossPercent:(int)v;
- (int)setDtx:(BOOL)v;  - (int)setBandwidth:(int)v;  - (int)setMaxBandwidth:(int)v;
- (int)setSignal:(int)v;  - (int)setLsbDepth:(int)v;  - (int)setExpertFrameDuration:(int)v;
- (int)setDredDuration:(int)units10ms;
- (int)reset;
@end

@interface RTCStandaloneOpusDecoder : NSObject
- (nullable instancetype)initWithSampleRate:(int)sampleRateHz channels:(int)channels
                                    options:(NSUInteger)options error:(NSError **)error;
@property(readonly) int sampleRateHz;  @property(readonly) int channels;
- (int)decode:(const uint8_t *)data length:(int)length pcm:(int16_t *)pcm
    frameSize:(int)frameSize fec:(BOOL)fec;
- (int)concealPcm:(int16_t *)pcm frameSize:(int)frameSize;
- (int)offerRedundancy:(const uint8_t *)data length:(int)length;
- (int)recoverableFramesForFrameSize:(int)frameSize;
- (int)decodeRecovered:(int)distanceFrames frameSize:(int)frameSize pcm:(int16_t *)pcm;
- (void)clearRedundancy;
- (int)setControl:(int)request value:(int32_t)value;
- (int)getControl:(int)request value:(int32_t *)value;
- (int)setComplexity:(int)v;
- (int)reset;
@end
```

Constants (same values as the Android ones): the enums `RTCStandaloneOpusError*`,
`RTCStandaloneOpusApplication*`, `RTCStandaloneOpusOptionRequireRedundancy`,
`RTCStandaloneOpusControl*` (the encoder's Set/Get, and `...ControlDecoder*` for the decoder:
SetComplexity, GetComplexity, SetGain, GetGain, SetPhaseInversionDisabled,
GetPhaseInversionDisabled, GetLastPacketDuration, GetBandwidth, GetSampleRate, GetPitch),
`RTCStandaloneOpusValue` (`Auto`, `BitrateMax`, `SignalVoice`, `SignalMusic`, `Bandwidth*`,
`FrameDuration*`), and the integers `RTCStandaloneOpusMaxPacketBytes`, `...MaxEncodeBytes`,
`...MaxFrameMs`, `...MaxRedundancyMs`, `...MaxRecoveredFrames`. The error domain of the
initialisers is the string constant `RTCStandaloneOpusErrorDomain` (`error.code` = the libopus
code).

## Semantics

Creation. `application`: VOIP 2048, AUDIO 2049, RESTRICTED_LOWDELAY 2051 (encoder only; the
decoder ignores it). `options`: 0, or the require-redundancy bit, which makes creation fail with
code `-5` when deep redundancy is not compiled into the library (use it when the application
cannot work without it). There is no fall-back and no pass-through.

`encode`. `frameSize` is samples per channel and must be a legal Opus frame length for the rate
(2.5 to 120 ms); `pcm` holds `frameSize * channels` interleaved samples; at most `maxBytes` bytes
are written. Returns the packet length: 1 for a discontinuous-transmission frame, otherwise the
packet. With CBR the length is the bitrate's (32 kbit/s at 60 ms is exactly 240 bytes). Too small
an output buffer returns an error and writes nothing past `maxBytes`.

Encoder controls (`setCtl` / `setControl` accept only these; anything else is `-5` and never
reaches libopus): application, bitrate (`BITRATE_MAX` = -1 or `AUTO` = -1000 accepted where
libopus accepts them), VBR, VBR constraint, complexity 0..10, in-band FEC, expected packet loss
0..100, DTX, bandwidth, maximum bandwidth, signal (voice 3001, music 3002), LSB depth, forced
channels, expert frame duration (`FRAME_DURATION_*`), prediction disabled, phase inversion
disabled, redundancy duration. Redundancy duration is the encoder's own setting, in units of 10 ms
(0..100), and is not the call setting. When it is above 0 the packets carry earlier audio in the
packet's padding; FEC and redundancy together are the caller's choice (the calls send never both;
this object does not decide for you). Getters exist for all of these.

`reset`: back to the state of a new object, settings kept (for the encoder: bitrate, complexity,
redundancy duration, ...). It does not shorten a stream: the next frame starts a new one. For the
decoder it also forgets the offered redundancy; the complexity, the gain and the phase-inversion
setting are kept (libopus' `OPUS_RESET_STATE` does not clear them).

`decode(data, offset, length, pcm, pcmOffset, frameSize, fec)`.
- `fec` false: decodes the packet. `frameSize` is room for the packet's duration (at most 120 ms).
- `fec` true: recovers the frame before this packet from the in-band forward error correction it
  carries (libopus decode with the FEC flag). `frameSize` is that earlier frame's length. Call it
  on the packet that follows the lost one, then decode that packet again with `fec` false (in that
  order; the standard libopus sequence).
- Returns samples per channel; `-1` for a null packet or a length of 0 (a lost frame is
  `conceal`).

`conceal(pcm, pcmOffset, frameSize)`: the frame is lost and nothing can recover it; libopus
conceals it (deep concealment when the decoder's complexity is 5 or more and it is compiled in;
the decoder default is libopus' own, not the calls').

Deep redundancy (decoder).
1. `offerRedundancy(packet)`: the packet arrived. Returns how many samples back from the start of
   that packet its redundancy reaches (0 if it has none; at most 1000 ms worth), or a negative
   code (`-5` if not compiled in). Replaces the previous offer. Parse only.
2. `recoverableFrames(frameSize)`: whole frames of that size the last offer can recover, at most
   16; 0 if nothing is offered.
3. `decodeRecovered(k, frameSize, ...)`: the frame that lies `k` frames before the offered packet
   (1 = the frame just before it). `1 <= k <= recoverableFrames(frameSize)`, otherwise `-1`. The
   first call after an offer runs the neural pass once for that packet; if that pass fails, this
   call and the later ones for the same offer return `-3` (internal error), until the next offer. Recover the oldest missing
   frame first (largest `k`), then decode the offered packet itself: recovered frames move the
   decoder state the way concealment does. Frames of different sizes may be requested from one
   offer.
4. `clearRedundancy()`: forget the offer (also done by `reset`).

Which frames are missing, whether a recovered frame is still useful, and where it goes in the
jitter buffer stay with the caller. A recovered frame is an approximation: it is a reconstruction
from the redundancy, not the lost audio.

Decoder controls (anything else is `-5`): set `CTL_DEC_SET_COMPLEXITY` 0..10,
`CTL_DEC_SET_GAIN` (Q8 dB), `CTL_DEC_SET_PHASE_INVERSION_DISABLED`; get
`CTL_DEC_GET_COMPLEXITY`, `CTL_DEC_GET_GAIN`, `CTL_DEC_GET_PHASE_INVERSION_DISABLED`,
`CTL_DEC_GET_LAST_PACKET_DURATION` (samples), `CTL_DEC_GET_BANDWIDTH`, `CTL_DEC_GET_SAMPLE_RATE`,
`CTL_DEC_GET_PITCH`.

## What a user of this interface must not assume

- The calls' redundancy setting does not turn redundancy on for this encoder, and this encoder's
  does not change the calls. Set the encoder's own `setDredDuration`.
- A handle is never tested with `<= 0` on the Android side: the native object's address is the
  handle and on arm64 Android 11+ it can be negative; only 0 means "no object" (the creation code
  comes back through an out array).
- The library is built for the architecture of the AAR (arm64-v8a only on Android). A 32-bit ARM
  device cannot load the engine and cannot use this interface.
- Not verified on a device: the interface was tested on a host (x86-64) with the sanitizers; the
  arm64 code comes from the CI build.
