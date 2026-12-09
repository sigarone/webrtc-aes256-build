#!/bin/sh
# prepare-trees.sh - build the two libopus source trees the benchmark compares, the way the
# pipeline builds them, without a Chromium checkout:
#   <dest>/old  the pinned third_party (55513e81 snapshot) + the P4a that was on OLD_REF + the old weights
#   <dest>/new  the same third_party + m150/ci/vendor-opus.sh (v1.6.1) + P4c + P4a of this checkout + the new weights
# Each has opus/BUILD.gn and opus/src (what build-variant.py reads).
# env OLD_P4A / OLD_FETCH: files to use instead of reading them from old_ref.
# usage: prepare-trees.sh <dest> [old_ref]    (old_ref: a git ref of this repo that still has the 55513e81 pipeline; default origin/main)
set -eu
DEST=$1
OLD_REF=${2:-origin/main}
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO=$(CDPATH= cd -- "$HERE/../.." && pwd)
TP_PIN=7c92732938de0ef7e28f5da231994723f938f407
mkdir -p "$DEST"; DEST=$(CDPATH= cd -- "$DEST" && pwd)
if [ ! -d "$DEST/tp-base/.git" ]; then
  mkdir -p "$DEST/tp-base"; cd "$DEST/tp-base"
  git init -q; git remote add o https://chromium.googlesource.com/chromium/src/third_party
  git fetch -q --filter=blob:none --depth 1 o "$TP_PIN"
  git sparse-checkout init --cone; git sparse-checkout set opus
  git -c advice.detachedHead=false checkout -q FETCH_HEAD
fi
[ "$(git -C "$DEST/tp-base" rev-parse HEAD)" = "$TP_PIN" ] || { echo "third_party is not at $TP_PIN" >&2; exit 1; }
rm -rf "$DEST/old" "$DEST/new"; cp -a "$DEST/tp-base" "$DEST/old"; cp -a "$DEST/tp-base" "$DEST/new"
# --- old
if [ -n "${OLD_P4A:-}" ]; then cp "$OLD_P4A" "$DEST/P4a-old.patch"; else git -C "$REPO" show "$OLD_REF:m150/patches/P4a-opus-dnn-osce-build.patch" > "$DEST/P4a-old.patch"; fi
git -C "$DEST/old" apply "$DEST/P4a-old.patch"
if [ -n "${OLD_FETCH:-}" ]; then cp "$OLD_FETCH" "$DEST/fetch-old.sh"; else git -C "$REPO" show "$OLD_REF:m150/fetch-opus-dnn-weights.sh" > "$DEST/fetch-old.sh"; fi
sh "$DEST/fetch-old.sh" "$DEST/old/opus/src"
# --- new
sh "$REPO/m150/ci/vendor-opus.sh" "$DEST/new" 22244de5a79bd1d6d623c32e72bf1954b56235be v1.6.1
git -C "$DEST/new" apply "$REPO/m150/patches/P4c-opus-161-chromium.patch"
git -C "$DEST/new" apply "$REPO/m150/patches/P4a-opus-dnn-osce-build.patch"
sh "$REPO/m150/fetch-opus-dnn-weights.sh" "$DEST/new/opus/src"
echo "prepared $DEST/old and $DEST/new"
