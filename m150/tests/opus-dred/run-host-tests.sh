#!/bin/sh
# run-host-tests.sh - compile and run the DRED recovery tests on the host,
# without a WebRTC checkout.
#
# usage: run-host-tests.sh <P25 patch> <opus_src> <work_dir>
#   <series_patch>  m150/patches/P25-opus-dred-send.patch: the recovery code
#                   is taken from the patch itself, so what is tested is what
#                   ships.
#   <opus_src>      xiph/opus v1.6.1 checkout with the DNN weights extracted
#                   (m150/fetch-opus-dnn-weights.sh already ran on it).
#   <work_dir>      scratch directory (created; builds two libopus copies).
# Builds libopus twice (with DRED, and without as the reference for the
# bit-exactness checks), the recovery code with AddressSanitizer and
# UndefinedBehaviorSanitizer, runs the tests and the cross-check.
# exit: 0 all passed | 1 a check failed | 2 usage / build problem
set -eu
[ $# -eq 3 ] || { echo "usage: $0 <series_patch> <opus_src> <work_dir>" >&2; exit 2; }
PATCH=$(CDPATH= cd -- "$(dirname -- "$1")" && pwd)/$(basename -- "$1")
OPUS=$(CDPATH= cd -- "$2" && pwd)
WORK=$3
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
mkdir -p "$WORK"
WORK=$(CDPATH= cd -- "$WORK" && pwd)
JOBS=${JOBS:-2}

echo "::group::extract the recovery code from the patch"
rm -rf "$WORK/src"
mkdir -p "$WORK/src"
(cd "$WORK/src" && git apply --include='modules/audio_coding/codecs/opus/opus_dred_recovery.*' --include='modules/audio_coding/neteq/recovered_frame_budget.h' "$PATCH")
ls "$WORK/src/modules/audio_coding/codecs/opus"
# The include path of the WebRTC tree, pointed at the plain libopus checkout.
mkdir -p "$WORK/src/third_party/opus"
ln -sfn "$OPUS" "$WORK/src/third_party/opus/src"
echo "::endgroup::"

build_opus() {
  name=$1; dred=$2
  echo "::group::libopus $name"
  mkdir -p "$WORK/build-$name"
  (cd "$WORK/build-$name" && cmake -G Ninja -DCMAKE_BUILD_TYPE=Release -DOPUS_DRED=$dred \
     -DOPUS_DEEP_PLC=ON -DOPUS_OSCE=OFF -DOPUS_BUILD_PROGRAMS=OFF -DOPUS_BUILD_TESTING=OFF \
     -DBUILD_SHARED_LIBS=OFF -DCMAKE_C_FLAGS="-O2 -fno-omit-frame-pointer" "$OPUS" >cmake.log 2>&1 \
   && ninja -j"$JOBS" >ninja.log 2>&1) || { tail -30 "$WORK/build-$name"/*.log; exit 2; }
  ls -l "$WORK/build-$name/libopus.a"
  echo "::endgroup::"
}
build_opus dred ON
build_opus nodred OFF

echo "::group::compile tests"
g++ -std=c++17 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined \
  -I"$WORK/src" -I"$OPUS/include" \
  "$HERE/dred_recovery_test.cc" "$WORK/src/modules/audio_coding/codecs/opus/opus_dred_recovery.cc" \
  "$WORK/build-dred/libopus.a" -lm -o "$WORK/dred_recovery_test"
gcc -O2 -I"$OPUS/include" "$HERE/ref_nodred.c" "$WORK/build-nodred/libopus.a" -lm -o "$WORK/ref_nodred"
echo "::endgroup::"

echo "::group::tests"
"$WORK/dred_recovery_test" run | tee "$WORK/test.log"
echo "::endgroup::"
grep -q ' 0 failed$' "$WORK/test.log" || { echo "::error::DRED host tests failed"; exit 1; }

echo "::group::cross-check against a libopus without DRED"
rm -rf "$WORK/x"; mkdir -p "$WORK/x"
"$WORK/dred_recovery_test" dump "$WORK/x"
"$WORK/ref_nodred" "$WORK/x"
cmp "$WORK/x/packets_off.bin" "$WORK/x/ref_packets_off.bin" \
  && echo "encoder with DRED compiled in but not requested: packets identical to a build without DRED"
cmp "$WORK/x/dec_off.pcm" "$WORK/x/ref_dec_off.pcm" \
  && echo "decoder with DRED compiled in, stream without redundancy: output identical"
cmp "$WORK/x/dec_on.pcm" "$WORK/x/ref_dec_on.pcm" \
  && echo "decoder with DRED compiled in, stream with redundancy: output identical to a decoder without DRED"
echo "::endgroup::"
echo "DRED host tests: ok"
