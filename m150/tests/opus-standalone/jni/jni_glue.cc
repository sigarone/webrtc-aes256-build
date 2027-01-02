// What jni_zero generates, written by hand for the test: the exported Java_ wrappers.
#include "sdk/android/src/jni/jni_helpers.h"
#include "standalone_opus.cc"
using namespace webrtc::jni;
#define PR(T, v) jni_zero::JavaParamRef<T>{v}

// Test seam for the handle. On arm64 Android 11+ the top byte of a heap pointer is a tag (0xB4), so a
// valid handle is a NEGATIVE jlong; the host's pointers are positive and would hide a "handle <= 0
// means failure" bug. The glue therefore hands the Java side every handle with the tag bits set and
// strips them again on the way in. Creation must also hand over a negative value, or the seam is dead.
static const uint64_t kTagBits = 0xB400000000000000ull;
static jlong Tag(jlong h) {
  if (!h) return 0;
  const jlong t = static_cast<jlong>(static_cast<uint64_t>(h) | kTagBits);
  if (t >= 0) abort();
  return t;
}
static jlong Untag(jlong h) { return static_cast<jlong>(static_cast<uint64_t>(h) & ~0xFF00000000000000ull); }
extern "C" {
#define E(ret, cls, name, ...) JNIEXPORT ret JNICALL Java_org_webrtc_##cls##_native##name(JNIEnv* env, jclass, ##__VA_ARGS__)
E(jstring, StandaloneOpus, Version) { return JNI_StandaloneOpus_Version(env).obj(); }
E(jstring, StandaloneOpus, BuildInfo) { return JNI_StandaloneOpus_BuildInfo(env).obj(); }
E(jint, StandaloneOpus, Flags) { return JNI_StandaloneOpus_Flags(env); }
E(jlong, StandaloneOpusEncoder, Create, jint a, jint b, jint c, jint d, jintArray err) { return Tag(JNI_StandaloneOpusEncoder_Create(env, a, b, c, d, PR(jintArray, err))); }
E(jint, StandaloneOpusEncoder, Encode, jlong h, jshortArray pcm, jint po, jint fs, jbyteArray out, jint oo, jint mb) { return JNI_StandaloneOpusEncoder_Encode(env, Untag(h), PR(jshortArray, pcm), po, fs, PR(jbyteArray, out), oo, mb); }
E(jint, StandaloneOpusEncoder, SetCtl, jlong h, jint r, jint v) { return JNI_StandaloneOpusEncoder_SetCtl(env, Untag(h), r, v); }
E(jint, StandaloneOpusEncoder, GetCtl, jlong h, jint r, jintArray v) { return JNI_StandaloneOpusEncoder_GetCtl(env, Untag(h), r, PR(jintArray, v)); }
E(jint, StandaloneOpusEncoder, Reset, jlong h) { return JNI_StandaloneOpusEncoder_Reset(env, Untag(h)); }
E(void, StandaloneOpusEncoder, Destroy, jlong h) { JNI_StandaloneOpusEncoder_Destroy(env, Untag(h)); }
E(jlong, StandaloneOpusDecoder, Create, jint a, jint b, jint c, jintArray err) { return Tag(JNI_StandaloneOpusDecoder_Create(env, a, b, c, PR(jintArray, err))); }
E(jint, StandaloneOpusDecoder, Decode, jlong h, jbyteArray d, jint o, jint l, jshortArray pcm, jint po, jint fs, jboolean fec) { return JNI_StandaloneOpusDecoder_Decode(env, Untag(h), PR(jbyteArray, d), o, l, PR(jshortArray, pcm), po, fs, fec); }
E(jint, StandaloneOpusDecoder, Offer, jlong h, jbyteArray d, jint o, jint l) { return JNI_StandaloneOpusDecoder_Offer(env, Untag(h), PR(jbyteArray, d), o, l); }
E(jint, StandaloneOpusDecoder, Recoverable, jlong h, jint fs) { return JNI_StandaloneOpusDecoder_Recoverable(env, Untag(h), fs); }
E(jint, StandaloneOpusDecoder, DecodeRecovered, jlong h, jint d, jint fs, jshortArray pcm, jint po) { return JNI_StandaloneOpusDecoder_DecodeRecovered(env, Untag(h), d, fs, PR(jshortArray, pcm), po); }
E(void, StandaloneOpusDecoder, ClearRedundancy, jlong h) { JNI_StandaloneOpusDecoder_ClearRedundancy(env, Untag(h)); }
E(jint, StandaloneOpusDecoder, SetCtl, jlong h, jint r, jint v) { return JNI_StandaloneOpusDecoder_SetCtl(env, Untag(h), r, v); }
E(jint, StandaloneOpusDecoder, GetCtl, jlong h, jint r, jintArray v) { return JNI_StandaloneOpusDecoder_GetCtl(env, Untag(h), r, PR(jintArray, v)); }
E(jint, StandaloneOpusDecoder, Reset, jlong h) { return JNI_StandaloneOpusDecoder_Reset(env, Untag(h)); }
E(void, StandaloneOpusDecoder, Destroy, jlong h) { JNI_StandaloneOpusDecoder_Destroy(env, Untag(h)); }
}
