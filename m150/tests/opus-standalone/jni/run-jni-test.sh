#!/bin/sh
# run-jni-test.sh - run the Java classes and the JNI code of the stand-alone Opus codec (P27) in a real
# JVM, with -Xcheck:jni and AddressSanitizer, against the libopus that run-host-tests.sh built
# (run that first: it leaves <work_dir>/build-dred/libopus.a, position independent).
#
# usage: run-jni-test.sh <webrtc_src> <work_dir>
#   <webrtc_src>  the patched WebRTC tree (the Java classes, the JNI file and the core are taken
#                 from it; NativeLibrary.java too). What is tested is what ships.
# The jni_zero-generated C entry points are written by hand in jni_glue.cc (they only forward to the
# JNI_* functions of standalone_opus.cc), and the few jni_zero/WebRTC helpers the JNI file uses are
# reduced to stand-ins in stubs/. The CI build of the AAR checks the generated side.
# exit: 0 all passed | 1 a check failed | 2 usage / build problem
set -eu
[ $# -eq 2 ] || { echo "usage: $0 <webrtc_src> <work_dir>" >&2; exit 2; }
SRC=$(CDPATH= cd -- "$1" && pwd)
WORK=$(CDPATH= cd -- "$2" && pwd)
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
CODEC=modules/audio_coding/codecs/opus
LIB="$WORK/build-dred/libopus.a"
[ -f "$LIB" ] || { echo "::error::$LIB missing: run run-host-tests.sh first" >&2; exit 2; }
JAVAC=$(command -v javac) || { echo "::error::no javac on PATH" >&2; exit 2; }
JHOME=$(CDPATH= cd -- "$(dirname -- "$(readlink -f "$JAVAC")")/.." && pwd)
JAVA="$JHOME/bin/java"
[ -f "$JHOME/include/jni.h" ] || { echo "::error::no jni.h under $JHOME/include" >&2; exit 2; }

J="$WORK/jni"
rm -rf "$J"; mkdir -p "$J/cls" "$J/stubs/sdk/android/generated_peerconnection_jni"
cp -r "$HERE/stubs/." "$J/stubs/"
for n in StandaloneOpus StandaloneOpusEncoder StandaloneOpusDecoder; do : > "$J/stubs/sdk/android/generated_peerconnection_jni/${n}_jni.h"; done

"$JAVAC" -d "$J/cls" "$SRC"/sdk/android/api/org/webrtc/StandaloneOpus*.java \
  "$SRC/sdk/android/src/java/org/webrtc/NativeLibrary.java" \
  "$SRC/sdk/android/api/org/webrtc/NativeLibraryLoader.java" \
  "$HERE/java/org/webrtc/Logging.java" "$HERE/java/org/webrtc/JniCheck.java"

g++ -std=c++17 -O1 -g -fPIC -shared -fsanitize=address,undefined -fno-sanitize-recover=undefined \
  -DQAUDION_OPUS_DEEP_PLC=1 \
  -I"$J/stubs" -I"$WORK/inc" -I"$SRC" -I"$JHOME/include" -I"$JHOME/include/linux" \
  -I"$SRC/sdk/android/src/jni/pc" \
  "$HERE/jni_glue.cc" "$SRC/$CODEC/opus_standalone.cc" "$LIB" -lm \
  -o "$J/libjingle_peerconnection_so.so"

ASANLIB=$(g++ -print-file-name=libasan.so)
LD_PRELOAD="$ASANLIB" ASAN_OPTIONS=detect_leaks=0 "$JAVA" -Xcheck:jni \
  -Djava.library.path="$J" -cp "$J/cls" org.webrtc.JniCheck | tee "$J/jni.log"
grep -q ' 0 failed$' "$J/jni.log" || { echo "::error::JNI host test failed"; exit 1; }
echo "stand-alone codec JNI test: ok"
