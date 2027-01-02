#!/bin/sh
# gn-wiring-check.sh - configure-only check of the Android build wiring of the stand-alone Opus codec (P27).
# It runs in minutes, before any compile: a wiring error (a poison rule, a missing dependency, a source
# that lands in the wrong target) fails here and not at the end of the long AAR build.
#
# usage: gn-wiring-check.sh <webrtc_src> [<out_dir>]
#   <webrtc_src>  the WebRTC source tree synced for android (sync.sh ... android,unix) with the series
#                 applied (apply-series.sh <src> android). Nothing is compiled.
# Checks, all on the Android arm64 configuration the release build uses:
#   1. gn gen succeeds (this is where the webrtc.gni poison rule is enforced: a target that is visible
#      to everyone and does not allow the poison "audio_codecs" may not reach the codec target);
#   2. gn check of the two targets P27 adds (include rules, generated headers), and of the two older
#      targets it adds a dependency to, where only a report that names a P27 file fails;
#   3. the JNI file is in standalone_opus_jni, not in peerconnection_jni, and the codec is not a
#      dependency of peerconnection_jni;
#   4. the shipped shared library reaches standalone_opus_jni (so the 19 JNI exports are linked in);
#   5. the four Java classes are sources of peerconnection_java (the library the shipped Java archive is
#      built from), the three native classes of the
#      generated JNI header target.
# exit: 0 ok | 1 a check failed | 2 usage / tooling problem
set -eu
[ $# -ge 1 ] || { echo "usage: $0 <webrtc_src> [<out_dir>]" >&2; exit 2; }
SRC=$1
OUT=${2:-out/wiring-android}
cd "$SRC"
GN=""
for c in buildtools/linux64/gn "$(command -v gn 2>/dev/null || true)"; do
  if [ -n "$c" ] && [ -x "$c" ]; then GN=$c; break; fi
done
[ -n "$GN" ] || { echo "::error::no gn (buildtools/linux64/gn or PATH)" >&2; exit 2; }

fail() { echo "::error::gn wiring: $1" >&2; exit 1; }

echo "::group::gn gen (android arm64)"
"$GN" gen "$OUT" --args='target_os="android" target_cpu="arm64" is_debug=false is_component_build=false rtc_include_tests=false rtc_build_examples=false rtc_build_tools=false rtc_enable_symbol_export=true use_rtti=true treat_warnings_as_errors=false is_java_debug=false rtc_qaudion_transport_strict=true' \
  || fail "gn gen failed (a poison rule or a missing dependency shows here)"
echo "::endgroup::"

echo "::group::gn check of the targets P27 adds"
for t in //modules/audio_coding:opus_standalone //sdk/android:standalone_opus_jni; do
  "$GN" check "$OUT" "$t" || fail "gn check $t"
done
echo "::endgroup::"

# The two older targets only gain a dependency. Their own sources carry include notes that gn check
# reports and the release build never evaluates, so a failure counts only when it names a P27 file.
echo "::group::gn check of the older targets P27 adds a dependency to (P27 files only)"
for t in //sdk/android:peerconnection_jni //sdk/android:libjingle_peerconnection_jni; do
  if ! chk=$("$GN" check "$OUT" "$t" 2>&1); then
    if printf '%s\n' "$chk" | grep -q -E 'standalone_opus|opus_standalone|StandaloneOpus'; then
      printf '%s\n' "$chk"
      fail "gn check $t reports a P27 file"
    fi
    echo "gn check $t: $(printf '%s\n' "$chk" | grep -c '^ERROR at') older include note(s), none in a P27 file"
  fi
done
echo "::endgroup::"

desc() { "$GN" desc "$OUT" "$1" "$2" 2>&1; }

desc //sdk/android:standalone_opus_jni sources | grep -q 'src/jni/pc/standalone_opus.cc' \
  || fail "standalone_opus.cc is not a source of standalone_opus_jni"
if desc //sdk/android:peerconnection_jni sources | grep -q 'standalone_opus'; then
  fail "standalone_opus.cc is still a source of peerconnection_jni (it may not depend on the poisonous codec)"
fi
# reaches <from> <to>: 0 when gn prints a path, 1 when it says there is none (gn words this as
# "No non-data paths found" or "No paths found"). A gn that fails, or prints
# anything else, fails the check (it must never pass by default).
reaches() {
  rp_out=$("$GN" path "$OUT" "$1" "$2" 2>&1) || fail "gn path $1 $2 itself failed: $rp_out"
  case $rp_out in
    *"No paths found"*|*"No non-data paths found"*) return 1 ;;
    *//*) return 0 ;;
    *) fail "gn path $1 $2 printed neither a path nor a 'no paths found' line: $rp_out" ;;
  esac
}
if reaches //sdk/android:peerconnection_jni //modules/audio_coding:opus_standalone; then
  fail "peerconnection_jni reaches the codec target"
fi
reaches //sdk/android:libjingle_peerconnection_so //sdk/android:standalone_opus_jni ||
  fail "libjingle_peerconnection_so does not reach standalone_opus_jni (the JNI exports would not ship)"
reaches //sdk/android:libjingle_peerconnection_so //modules/audio_coding:opus_standalone ||
  fail "libjingle_peerconnection_so does not reach the codec"

# in_target <java file> <target label>: the file is a source or input of the target or of one of the
# inner targets its template creates (their labels start with the target's label). The templates differ
# between revisions in which inner target holds the files, so the question goes through gn refs. When gn
# names no target at all for the file the answer is unknown: that is reported and does not fail, the
# release gates on the built library still check the classes and the exports.
in_target() {
  it_refs=$("$GN" refs "$OUT" "//sdk/android/api/org/webrtc/$1" 2>&1) || fail "gn refs $1 itself failed: $it_refs"
  case $it_refs in
    *"$2"*) return 0 ;;
    *//*) printf '%s\n' "$it_refs"; fail "$1 is not in $2 (gn names the targets above)" ;;
    *) echo "::warning::gn wiring: gn refs names no target for $1 (answer unknown): $it_refs" ;;
  esac
}
for f in StandaloneOpus StandaloneOpusDecoder StandaloneOpusEncoder StandaloneOpusException; do
  in_target "$f.java" //sdk/android:peerconnection_java
done
for f in StandaloneOpus StandaloneOpusDecoder StandaloneOpusEncoder; do
  in_target "$f.java" //sdk/android:generated_peerconnection_jni
done

echo "gn wiring: ok"
