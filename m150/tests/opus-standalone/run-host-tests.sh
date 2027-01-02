#!/bin/sh
# run-host-tests.sh - compile and run the tests of the stand-alone Opus codec (P27) on the host,
# under AddressSanitizer and UndefinedBehaviorSanitizer, without building WebRTC.
#
# usage: run-host-tests.sh <webrtc_src> <opus_src> <work_dir>
#   <webrtc_src>  the WebRTC source tree with the patch series applied (m150/apply-series.sh).
#                 Only five files are taken from it: opus_standalone.{h,cc} (the code under
#                 test), and, for the independence test, the engine's own call codec
#                 (opus_interface.cc, opus_inst.h) and its process-wide tuning
#                 (qaudion_tuning.{h,cc}). What is tested is what ships.
#   <opus_src>    xiph/opus v1.6.1 checkout with the DNN weights extracted
#                 (m150/fetch-opus-dnn-weights.sh already ran on it).
#   <work_dir>    scratch directory (created; builds two libopus copies).
# The test is linked twice: against libopus with deep redundancy (every test) and against a
# libopus without it (the feature is absent: creation with the require-redundancy option fails
# loudly, the redundancy calls return typed errors, everything else still matches plain libopus).
# It also checks that the code under test has no undefined reference to the engine's wrappers
# or tuning (nm on the object file).
# exit: 0 all passed | 1 a check failed | 2 usage / build problem
set -eu
[ $# -eq 3 ] || { echo "usage: $0 <webrtc_src> <opus_src> <work_dir>" >&2; exit 2; }
SRC=$(CDPATH= cd -- "$1" && pwd)
OPUS=$(CDPATH= cd -- "$2" && pwd)
WORK=$3
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
mkdir -p "$WORK"
WORK=$(CDPATH= cd -- "$WORK" && pwd)
JOBS=${JOBS:-2}
CODEC=modules/audio_coding/codecs/opus

for f in $CODEC/opus_standalone.cc $CODEC/opus_standalone.h $CODEC/opus_interface.cc \
         $CODEC/opus_interface.h $CODEC/opus_inst.h rtc_base/qaudion_tuning.cc rtc_base/qaudion_tuning.h; do
  [ -f "$SRC/$f" ] || { echo "::error::$SRC/$f not found (series applied?)" >&2; exit 2; }
done

# The include path of the WebRTC tree, pointed at the plain libopus checkout, in front of the tree
# (so that third_party/opus/src/include/opus.h is the reference checkout's), and the few
# rtc_base headers the engine's call codec needs, reduced to stand-ins.
rm -rf "$WORK/inc"
mkdir -p "$WORK/inc/third_party/opus"
ln -sfn "$OPUS" "$WORK/inc/third_party/opus/src"

build_opus() {
  name=$1; dred=$2
  echo "::group::libopus $name"
  mkdir -p "$WORK/build-$name"
  (cd "$WORK/build-$name" && cmake -G Ninja -DCMAKE_BUILD_TYPE=Release -DOPUS_DRED=$dred \
     -DOPUS_DEEP_PLC=ON -DOPUS_OSCE=OFF -DOPUS_BUILD_PROGRAMS=OFF -DOPUS_BUILD_TESTING=OFF \
     -DBUILD_SHARED_LIBS=OFF -DCMAKE_POSITION_INDEPENDENT_CODE=ON -DCMAKE_C_FLAGS="-O2 -fno-omit-frame-pointer" "$OPUS" >cmake.log 2>&1 \
   && ninja -j"$JOBS" >ninja.log 2>&1) || { tail -30 "$WORK/build-$name"/*.log; exit 2; }
  ls -l "$WORK/build-$name/libopus.a"
  echo "::endgroup::"
}
build_opus dred ON
build_opus nodred OFF

CXXFLAGS="-std=c++17 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined \
  -DQAUDION_OPUS_DEEP_PLC=1 -DQAUDION_TRANSPORT_STRICT=1 -I$HERE/shim -I$WORK/inc -I$SRC -I$OPUS/include"

echo "::group::the code under test has no reference to the engine's codec wrappers or tuning"
g++ $CXXFLAGS -c "$SRC/$CODEC/opus_standalone.cc" -o "$WORK/opus_standalone.o"
nm -u "$WORK/opus_standalone.o" | c++filt > "$WORK/standalone-undefined.txt"
if grep -E 'WebRtcOpus|qaudion|rtc::|RTC_|opus_interface|opus_dred_recovery' "$WORK/standalone-undefined.txt"; then
  echo "::error::opus_standalone.o references the call codec or its tuning"; exit 1
fi
grep -E ' (opus_|_Z.*opus_)' "$WORK/standalone-undefined.txt" | awk '{print $2}' | sort -u | tr '\n' ' '
echo
echo "none: only libopus and the C++ runtime"
echo "::endgroup::"

for name in dred nodred; do
  echo "::group::compile and run against libopus ($name)"
  g++ $CXXFLAGS "$HERE/standalone_test.cc" "$SRC/$CODEC/opus_standalone.cc" \
    "$SRC/$CODEC/opus_interface.cc" "$SRC/rtc_base/qaudion_tuning.cc" \
    "$WORK/build-$name/libopus.a" -Wl,--wrap=opus_dred_process -lm -lpthread \
    -o "$WORK/standalone_test_$name"
  "$WORK/standalone_test_$name" | tee "$WORK/test-$name.log"
  echo "::endgroup::"
  grep -q ' 0 failed$' "$WORK/test-$name.log" || { echo "::error::stand-alone codec host tests failed ($name)"; exit 1; }
done
echo "stand-alone codec host tests: ok"
