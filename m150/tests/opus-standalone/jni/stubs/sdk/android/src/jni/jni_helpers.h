// Test stand-in for the WebRTC/jni_zero helpers used by standalone_opus.cc.
#pragma once
#include <jni.h>
#include <string>
namespace jni_zero {
template <class T> struct JavaParamRef { T obj_; T obj() const { return obj_; } };
template <class T> struct ScopedJavaLocalRef { T obj_; T obj() const { return obj_; } };
}
namespace webrtc { namespace jni {
inline jni_zero::ScopedJavaLocalRef<jstring> NativeToJavaString(JNIEnv* env, const std::string& s) {
  return {env->NewStringUTF(s.c_str())};
}
}}
