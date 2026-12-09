#!/bin/sh
# sync.sh - install a PINNED depot_tools, then gclient sync the M150
# webrtc-sdk/webrtc source at an EXACT commit, and hard-verify afterwards
# that src, third_party/boringssl/src and third_party/opus/src all landed on
# the pinned commits (fail closed on ANY mismatch: a moved fork tag, a drifted
# DEPS entry, a partial/failed sync must never silently proceed to a build).
#
# Why a fork tag and not `gclient sync --revision src@<sha>` on the upstream
# webrtc-sdk/webrtc.git URL directly: GitHub's shallow-clone protocol refuses
# `git fetch <sha> --depth=1` for a commit that is not a ref tip (confirmed
# for this exact repo by this project's own M144 CI history - see build.yml's
# webrtc_ref comment). A lightweight tag on a fork IS a ref tip and IS
# shallow-fetchable. This script therefore syncs from a fork URL (default
# https://github.com/sigarone/webrtc.git, override with WEBRTC_FORK_URL) at a
# tag/ref name, and then hard-checks the resulting commit against the full
# 40-hex pin below - so a moved/wrong tag fails the build instead of silently
# shipping the wrong source. See Appendix B of webrtc-plan.md for the exact
# public commands (repo sync + tag creation) the fork owner runs once before
# a webrtc_ref depending on them can be dispatched - this script does not and
# cannot perform those, by design (no push access from CI).
#
# usage: sync.sh <workdir> <webrtc_ref> <target_os_csv>
#   <workdir>        e.g. /home/runner/webrtc - gets .gclient + src/ under it
#   <webrtc_ref>     tag/branch on the fork (see above). Charset-restricted.
#   <target_os_csv>  gclient target_os, comma separated, e.g. "android,unix"
#                     or "ios,mac"
# env:
#   WEBRTC_FORK_URL     default https://github.com/sigarone/webrtc.git
#   SYNC_RESOURCES_CACHE  optional directory (outside <workdir>/src) holding a CI
#                       cache of the sha1-addressed test blobs that the
#                       `chromium-webrtc-resources` gclient hook downloads into
#                       src/resources (4-5 minutes of every sync). Unix only.
#                       Unset = no cache, behaviour identical to before. See
#                       "resources cache" below for why it cannot change what
#                       is built.
#
# depot_tools is pinned below (DEPOT_TOOLS_SHA), the same way WEBRTC_PIN/
# BORINGSSL_PIN/OPUS_PIN are: a hardcoded 40-hex constant, not an
# Actions-variable input. Finding #18 was that an UNPINNED depot_tools
# drifts silently; a workflow-level override would reopen exactly that hole
# (a vars/secrets value that can be changed without a patch review would
# just move the drift one layer up), so there is deliberately no env
# override here - integrator, stage 2. To re-pin (e.g. depot_tools ships a
# breaking change for this m150 cut), edit DEPOT_TOOLS_SHA below in a
# reviewed commit, the same way the source pins above are re-pinned.
# Windows (Git Bash on a windows-2022 runner, target_os "win"): the same pins
# and the same hard verification apply. Only the depot_tools bootstrap and the
# gclient launcher differ (depot_tools' Windows bootstrap is bootstrap/
# win_tools.bat, and gclient is run through gclient.bat under cmd). The
# caller must also export DEPOT_TOOLS_WIN_TOOLCHAIN=0 so runhooks uses the
# runner's own Visual Studio instead of Google's internal toolchain package.
# exit: 0 ok | 1 sync/verification failed | 2 usage/env problem
set -eu

usage() { echo "usage: $0 <workdir> <webrtc_ref> <target_os_csv>" >&2; exit 2; }
[ $# -eq 3 ] || usage
WORKDIR=$1
WEBRTC_REF=$2
TARGET_OS_CSV=$3

case "$WEBRTC_REF" in ''|*[!A-Za-z0-9._/-]*) echo "::error::sync: webrtc_ref charset [A-Za-z0-9._/-] only" >&2; exit 2 ;; esac
case "$TARGET_OS_CSV" in ''|*[!A-Za-z0-9,_-]*) echo "::error::sync: target_os charset [A-Za-z0-9,_-] only" >&2; exit 2 ;; esac

: "${WEBRTC_FORK_URL:=https://github.com/sigarone/webrtc.git}"
# Pinned 2026-09-28 (chromium/tools/depot_tools HEAD at that date, per
# `git ls-remote https://chromium.googlesource.com/chromium/tools/depot_tools.git HEAD`,
# contemporary with the m150 cut). Hardcoded, no env override - see the
# comment block above.
DEPOT_TOOLS_SHA=a07c06fe67a1a9d64ac4728df3a11c1ceb0cf73e
case "$DEPOT_TOOLS_SHA" in [0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f]) ;; *) echo "::error::sync: DEPOT_TOOLS_SHA must be a full 40-hex commit" >&2; exit 2 ;; esac

# Pins resolved 2026-09-28 (re-pinned 2026-12-04: the DEPS entries below are identical at both webrtc commits) from webrtc-sdk/webrtc@a6e44487fb2a1bf9d6e741fe25cb21d21d478215's
# own DEPS file (raw.githubusercontent.com), i.e. these are NOT independently
# chosen - they are exactly what that commit's DEPS says src/third_party/{
# boringssl,opus}/src must be at. See m150/README.md for how to re-derive
# them if the source author ever re-pins webrtc_ref.
WEBRTC_PIN=a6e44487fb2a1bf9d6e741fe25cb21d21d478215
BORINGSSL_PIN=f91f1447397c6719f9774dfb8e67329378e1f3d3
# src/third_party is its own repo (chromium/src/third_party, DEPS line 88-89
# at WEBRTC_PIN). Opus is NOT a separate git checkout at this revision: it
# is vendored inline in that repo under opus/src, so it is pinned by
# THIRD_PARTY_PIN and cross-checked through the upstream revision recorded
# in third_party/opus/README.chromium (security review, stage 3: the
# previous check looked for third_party/opus/src/.git, which does not exist,
# so every sync would have failed closed).
THIRD_PARTY_PIN=7c92732938de0ef7e28f5da231994723f938f407
# libopus: the copy inside THIRD_PARTY_PIN is the 55513e81 snapshot
# (OPUS_BASE_PIN, v1.5.2-84, checked below through its README.chromium: it is
# the base P4c's BUILD.gn hunks apply to). Before any patch is applied,
# m150/ci/vendor-opus.sh replaces third_party/opus/src with xiph/opus v1.6.1
# (OPUS_PIN, tag OPUS_TAG; full-sha verified there) and re-stages it. Keep
# OPUS_PIN identical to m150/buildinfo.py and m150/opus/README.chromium.
OPUS_BASE_PIN=55513e81d8f606bd75d0ff773d2144e5f2a732f5
OPUS_PIN=22244de5a79bd1d6d623c32e72bf1954b56235be
OPUS_TAG=v1.6.1
# Dependencies that carry U-* backport patches (same DEPS file): the patches are written against
# exactly these revisions.
DAV1D_PIN=1718ff9aded99f0a89f5c7940d6afb8948301e33
LIBVPX_PIN=31af37b1bd2774d11a932c1cd9a3849328375f64
LIBYUV_PIN=de63bd90f4396313f864ad58b65279e7894451a9

case "$(uname -s 2>/dev/null || echo unknown)" in MINGW*|MSYS*|CYGWIN*) IS_WIN=1 ;; *) IS_WIN=0 ;; esac
if [ "$IS_WIN" -eq 1 ]; then
  # A CRLF checkout would make every m150 patch (LF) fail `git apply --check`,
  # and Chromium paths exceed MAX_PATH.
  git config --global core.autocrlf false
  git config --global core.longpaths true
  git config --global core.symlinks true
  git config --global core.filemode false
fi

mkdir -p "$WORKDIR"
WORKDIR=$(CDPATH= cd -- "$WORKDIR" && pwd)

echo "::group::sync: install depot_tools @ $DEPOT_TOOLS_SHA"
if [ ! -d "$WORKDIR/depot_tools/.git" ]; then
  git clone https://chromium.googlesource.com/chromium/tools/depot_tools.git "$WORKDIR/depot_tools"
fi
git -C "$WORKDIR/depot_tools" fetch --depth 1 origin "$DEPOT_TOOLS_SHA"
git -C "$WORKDIR/depot_tools" checkout --detach "$DEPOT_TOOLS_SHA"
ACTUAL_DT=$(git -C "$WORKDIR/depot_tools" rev-parse HEAD)
[ "$ACTUAL_DT" = "$DEPOT_TOOLS_SHA" ] || { echo "::error::sync: depot_tools checkout landed on $ACTUAL_DT, not $DEPOT_TOOLS_SHA" >&2; exit 1; }
echo "$WORKDIR/depot_tools" >> "${GITHUB_PATH:-/dev/null}" 2>/dev/null || true
PATH="$WORKDIR/depot_tools:$PATH"
export PATH DEPOT_TOOLS_UPDATE=0
# DEPOT_TOOLS_UPDATE=0 (needed so the pin above can never be moved by a
# self-update) also skips the only step that normally bootstraps depot_tools'
# hermetic python3 (python3_bin_reldir.txt). Without it the python-bin/python3
# wrapper that GN/ninja actions can end up calling exits 1 ("need to
# initialize depot_tools") - the M144 iOS workflows hit exactly this. Run
# depot_tools' own ensure_bootstrap once, from the pinned checkout (its CIPD
# manifests are part of the pinned commit), and fail closed if it did not
# produce the file.
if [ "$IS_WIN" -eq 1 ]; then
  cmd //c "$(cygpath -w "$WORKDIR/depot_tools/bootstrap/win_tools.bat")"
else
  bash "$WORKDIR/depot_tools/ensure_bootstrap"
fi
[ -f "$WORKDIR/depot_tools/python3_bin_reldir.txt" ] || { echo "::error::sync: depot_tools python3 bootstrap did not produce python3_bin_reldir.txt" >&2; exit 1; }
echo "::endgroup::"

# --- resources cache ---------------------------------------------------------
# The `download_from_google_storage ... chromium-webrtc-resources src/resources`
# hook fetches, for every `<file>.sha1` the pinned webrtc commit tracks under
# src/resources, the blob `<file>` whose sha1 is the content of that .sha1 file.
# The blobs are test data only (nothing under src/resources is compiled into an
# AAR or xcframework), but the download costs 4-5 minutes per run.
# With SYNC_RESOURCES_CACHE set, blobs saved by an earlier run are put back
# between `gclient sync --nohooks` and `gclient runhooks`, so the hook finds
# them and skips the download. Why this cannot change what is built:
#   - only a blob that the freshly checked-out tree names through a sibling
#     .sha1 file is restored; nothing else from the cache enters the tree;
#   - after the hook, EVERY .sha1 under src/resources is re-checked here against
#     the sha1 of its blob (fail closed on a missing or different one),
#     independently of what the hook itself does. A stale or tampered cache
#     entry can therefore at worst cost the time it was meant to save;
#   - only blobs that passed that check are written back to the cache dir.
RES_CACHE=${SYNC_RESOURCES_CACHE:-}
sha1_of() {
  if command -v sha1sum >/dev/null 2>&1; then sha1sum "$1" | awk '{print $1}'; else shasum -a 1 "$1" | awk '{print $1}'; fi
}
resources_restore() {
  [ -n "$RES_CACHE" ] || return 0
  rdir="$WORKDIR/src/resources"
  if [ ! -d "$RES_CACHE/resources" ] || [ ! -d "$rdir" ]; then
    echo "sync: resources cache: cold, nothing to restore"
    return 0
  fi
  rlist=$(mktemp); rcount=0
  find "$rdir" -type f -name '*.sha1' > "$rlist"
  while IFS= read -r rf; do
    rrel=${rf#"$rdir"/}; rblob=${rrel%.sha1}
    rsrc="$RES_CACHE/resources/$rblob"
    if [ -f "$rsrc" ] && [ ! -L "$rsrc" ] && [ ! -e "$rdir/$rblob" ]; then
      mkdir -p "$(dirname "$rdir/$rblob")"
      cp -p "$rsrc" "$rdir/$rblob"
      rcount=$((rcount + 1))
    fi
  done < "$rlist"
  rm -f "$rlist"
  echo "sync: resources cache: restored $rcount blob(s) before the hook"
}
resources_verify_and_save() {
  [ -n "$RES_CACHE" ] || return 0
  rdir="$WORKDIR/src/resources"
  [ -d "$rdir" ] || { echo "::error::sync: $rdir missing after runhooks" >&2; exit 1; }
  rlist=$(mktemp); rkeep=$(mktemp); rtotal=0; rsaved=0; rpruned=0
  find "$rdir" -type f -name '*.sha1' > "$rlist"
  mkdir -p "$RES_CACHE/resources"
  while IFS= read -r rf; do
    rrel=${rf#"$rdir"/}; rblob=${rrel%.sha1}
    rwant=$(awk 'NR==1{print $1}' "$rf")
    if [ ! -f "$rdir/$rblob" ] || [ -L "$rdir/$rblob" ]; then
      echo "::error::sync: src/resources/$rblob is missing after the resources hook" >&2; exit 1
    fi
    rgot=$(sha1_of "$rdir/$rblob")
    if [ "$rgot" != "$rwant" ]; then
      echo "::error::sync: src/resources/$rblob has sha1 $rgot, its .sha1 file says $rwant" >&2; exit 1
    fi
    rtotal=$((rtotal + 1))
    echo "$rblob" >> "$rkeep"
    if ! cmp -s "$rdir/$rblob" "$RES_CACHE/resources/$rblob" 2>/dev/null; then
      mkdir -p "$(dirname "$RES_CACHE/resources/$rblob")"
      cp -p "$rdir/$rblob" "$RES_CACHE/resources/$rblob"
      rsaved=$((rsaved + 1))
    fi
  done < "$rlist"
  # drop whatever the cache dir holds that the pinned tree does not name
  find "$RES_CACHE/resources" -type f > "$rlist"
  while IFS= read -r rf; do
    rrel=${rf#"$RES_CACHE/resources"/}
    if ! grep -qxF -- "$rrel" "$rkeep"; then rm -f "$rf"; rpruned=$((rpruned + 1)); fi
  done < "$rlist"
  rm -f "$rlist" "$rkeep"
  echo "sync: resources: $rtotal blob(s) verified against their .sha1; cache dir: $rsaved written, $rpruned pruned"
  du -sh "$RES_CACHE/resources" 2>/dev/null || true
}

echo "::group::sync: gclient config + sync ($WEBRTC_REF, target_os=$TARGET_OS_CSV)"
TARGET_OS_PY=$(printf '%s' "$TARGET_OS_CSV" | awk -F',' '{for(i=1;i<=NF;i++){printf "\"%s\"%s", $i, (i<NF?", ":"")}}')
cat > "$WORKDIR/.gclient" <<EOF
solutions = [{
  "name": "src",
  "url": "${WEBRTC_FORK_URL}@${WEBRTC_REF}",
  "deps_file": "DEPS",
  "managed": False,
  "custom_deps": {},
}]
target_os = [${TARGET_OS_PY}]
EOF
(
  cd "$WORKDIR"
  if [ "$IS_WIN" -eq 1 ]; then
    cmd //c "gclient.bat sync --no-history --shallow --nohooks"
    # build/util/lastchange.py finds no Change-Id commit in the shallow
    # checkout, falls back to commit time 0 and lld-link then fails with
    # "invalid timestamp: -2142000" (/TIMESTAMP is derived from it). Give it
    # the commit time of the pinned webrtc commit instead (reproducible).
    COMMIT_CT=$(git -C "$WORKDIR/src" log -1 --format=%ct)
    BASE_COMMIT_HASH=$(git -C "$WORKDIR/src" rev-parse HEAD)
    BASE_COMMIT_SUBMISSION_MS=$((COMMIT_CT * 1000))
    export BASE_COMMIT_HASH BASE_COMMIT_SUBMISSION_MS
    cmd //c "gclient.bat runhooks"
  else
    gclient sync --no-history --shallow --nohooks
    resources_restore
    gclient runhooks
    resources_verify_and_save
  fi
)
echo "::endgroup::"

echo "::group::sync: hard pin verification (fail closed)"
fail=0
check_pin() {
  label=$1; dir=$2; want=$3
  if [ ! -d "$dir/.git" ]; then
    echo "::error::sync: $label checkout missing at $dir" >&2
    fail=1
    return
  fi
  got=$(git -C "$dir" rev-parse HEAD)
  echo "$label: got=$got want=$want"
  if [ "$got" != "$want" ]; then
    echo "::error::sync: $label is at $got, expected exactly $want (full 40-hex, not a prefix match)" >&2
    fail=1
  fi
}
check_pin "webrtc src"           "$WORKDIR/src"                             "$WEBRTC_PIN"
check_pin "third_party"           "$WORKDIR/src/third_party"                 "$THIRD_PARTY_PIN"
check_pin "third_party/boringssl" "$WORKDIR/src/third_party/boringssl/src"  "$BORINGSSL_PIN"
check_pin "third_party/dav1d"     "$WORKDIR/src/third_party/dav1d/libdav1d"      "$DAV1D_PIN"
check_pin "third_party/libvpx"    "$WORKDIR/src/third_party/libvpx/source/libvpx" "$LIBVPX_PIN"
check_pin "third_party/libyuv"    "$WORKDIR/src/third_party/libyuv"              "$LIBYUV_PIN"
# Opus: inline in the third_party repo verified just above. Its README must
# name the base snapshot (OPUS_BASE_PIN) before the replacement, and the
# pinned xiph/opus release (OPUS_PIN) after it; opus/src must not have been
# turned into a separate (unverified) checkout by a DEPS change.
OPUS_README="$WORKDIR/src/third_party/opus/README.chromium"
if [ -d "$WORKDIR/src/third_party/opus/src/.git" ]; then
  echo "::error::sync: third_party/opus/src is a separate checkout now - the vendor-opus.sh/P4c pair assumes the inline copy" >&2
  fail=1
elif ! grep -qx "Revision: $OPUS_BASE_PIN" "$OPUS_README" 2>/dev/null; then
  echo "::error::sync: $OPUS_README does not record 'Revision: $OPUS_BASE_PIN' (the base copy P4c is written against)" >&2
  fail=1
else
  echo "third_party/opus: inline in third_party@$THIRD_PARTY_PIN, base Revision: $OPUS_BASE_PIN"
fi
[ "$fail" -eq 0 ] || { echo "::error::sync: one or more source pins do not match - refusing to build from an unverified tree" >&2; exit 1; }
echo "::endgroup::"

# libopus v1.6.1 replaces the vendored snapshot (fails closed on a sha mismatch).
SYNC_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
echo "::group::sync: vendor xiph/opus $OPUS_TAG ($OPUS_PIN)"
sh "$SYNC_DIR/vendor-opus.sh" "$WORKDIR/src/third_party" "$OPUS_PIN" "$OPUS_TAG"
if ! grep -qx "Revision: $OPUS_PIN" "$OPUS_README" 2>/dev/null; then
  echo "::error::sync: $OPUS_README does not record 'Revision: $OPUS_PIN' after vendor-opus.sh" >&2
  exit 1
fi
echo "third_party/opus: README.chromium Revision: $OPUS_PIN"
echo "::endgroup::"

du -sh "$WORKDIR/src" 2>/dev/null || true
echo "sync: ok - src=$WEBRTC_PIN third_party=$THIRD_PARTY_PIN boringssl=$BORINGSSL_PIN opus=$OPUS_PIN depot_tools=$DEPOT_TOOLS_SHA"
