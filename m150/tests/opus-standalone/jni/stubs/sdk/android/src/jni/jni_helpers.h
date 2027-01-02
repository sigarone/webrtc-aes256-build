// Test stand-in for the WebRTC/jni_zero helpers used by standalone_opus.cc.
#pragma once
#include <jni.h>
#include <string>
namespace jni_zero {
template <class T> struct JavaRef { T obj_; T obj() const { return obj_; } };
template <class T> struct ScopedJavaLocalRef { T obj_; T obj() const { return obj_; } };
}
// As in the tree: the parameter alias lives in the webrtc namespace (native_api/jni/scoped_java_ref.h).
namespace webrtc { template <class T> using JavaParamRef = jni_zero::JavaRef<T>; }
namespace webrtc { namespace jni {
inline jni_zero::ScopedJavaLocalRef<jstring> NativeToJavaString(JNIEnv* env, const std::string& s) {
  return {env->NewStringUTF(s.c_str())};
}
}}
