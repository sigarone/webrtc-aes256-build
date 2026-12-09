#!/bin/sh
# vendor-opus.sh - replace the libopus that Chromium's src/third_party vendors
# (third_party/opus/src) with the xiph/opus release pinned below (v1.6.1),
# and re-stage it in the third_party repo so the rest of the pipeline
# (apply-series.sh's `git apply --cached` dry run, the hard pin check in
# sync.sh) sees the new tree as the base it patches.
#
# Why this exists: src/third_party is pinned by webrtc's own DEPS, and at that
# pin Chromium's copy of Opus is the 55513e81 snapshot (v1.5.2-84). Chromium
# moved its copy to v1.6.1 later (chromium/src/third_party 2a9d2052, "opus:
# Roll to v1.6.1"), but it also stopped carrying the dnn/ sources, which
# deep PLC and OSCE (patch P4a) need. So the source comes from upstream at an
# exact commit, and the two local changes Chromium keeps on top of upstream
# (no assertion messages in official builds; AVX2 rounding-shift overflow)
# are applied by the series patch P4c, together with Chromium's v1.6.1
# BUILD.gn changes.
#
# Integrity: the clone is fetched by the release TAG (a ref tip, so shallow
# fetch works on GitHub and on gitlab.xiph.org) and the resulting commit must
# be exactly OPUS_PIN (full 40-hex compare, fail closed) - a moved tag or a
# mirror serving something else stops the build. The pin is duplicated in
# m150/ci/sync.sh and m150/buildinfo.py (shell and Python cannot share an
# include); sync.sh passes it in as an argument and refuses a different value.
#
# usage: vendor-opus.sh <third_party_dir> <opus_commit> <upstream_tag>
#   <third_party_dir>  <workdir>/src/third_party (a git checkout)
# env: OPUS_UPSTREAM_URLS  space separated clone URLs, tried in order
#      (default: GitHub mirror, then xiph's own GitLab)
# exit: 0 ok | 1 fetch/verify failed | 2 usage problem
set -eu

usage() { echo "usage: $0 <third_party_dir> <opus_commit> <upstream_tag>" >&2; exit 2; }
[ $# -eq 3 ] || usage
TP=$1
OPUS_PIN=$2
OPUS_TAG=$3

case "$OPUS_PIN" in
  [0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f]) ;;
  *) echo "::error::vendor-opus: opus_commit must be a full 40-hex sha" >&2; exit 2 ;;
esac
case "$OPUS_TAG" in ''|*[!A-Za-z0-9._-]*) echo "::error::vendor-opus: upstream_tag charset [A-Za-z0-9._-] only" >&2; exit 2 ;; esac
[ -d "$TP/.git" ] || { echo "::error::vendor-opus: $TP is not a git checkout" >&2; exit 2; }
[ -d "$TP/opus" ] || { echo "::error::vendor-opus: $TP/opus missing (gclient sync incomplete?)" >&2; exit 2; }
TP=$(CDPATH= cd -- "$TP" && pwd)
SELF_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
README_SRC="$SELF_DIR/../opus/README.chromium"
[ -f "$README_SRC" ] || { echo "::error::vendor-opus: $README_SRC missing" >&2; exit 2; }
grep -qx "Revision: $OPUS_PIN" "$README_SRC" || { echo "::error::vendor-opus: m150/opus/README.chromium does not record 'Revision: $OPUS_PIN'" >&2; exit 2; }

: "${OPUS_UPSTREAM_URLS:=https://github.com/xiph/opus.git https://gitlab.xiph.org/xiph/opus.git}"

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

echo "::group::vendor-opus: fetch xiph/opus $OPUS_TAG"
GOT=""
for url in $OPUS_UPSTREAM_URLS; do
  i=0
  while [ "$i" -lt 3 ]; do
    i=$((i + 1))
    rm -rf "$WORK/up"
    if git -c advice.detachedHead=false clone --quiet --depth 1 --branch "$OPUS_TAG" "$url" "$WORK/up"; then
      GOT=$(git -C "$WORK/up" rev-parse HEAD)
      break 2
    fi
    echo "clone attempt $i of $url failed"
    sleep $((i * 3))
  done
done
[ -n "$GOT" ] || { echo "::error::vendor-opus: could not clone $OPUS_TAG from any of: $OPUS_UPSTREAM_URLS" >&2; exit 1; }
echo "opus: got=$GOT want=$OPUS_PIN"
if [ "$GOT" != "$OPUS_PIN" ]; then
  echo "::error::vendor-opus: tag $OPUS_TAG resolves to $GOT, expected exactly $OPUS_PIN (full 40-hex, not a prefix match)" >&2
  exit 1
fi
echo "::endgroup::"

echo "::group::vendor-opus: replace third_party/opus/src and README.chromium"
# What is NOT copied: training code, docs, CI and alternative build systems.
# Everything libopus, its unit tests and the GN test targets compile is.
rm -rf "$TP/opus/src"
mkdir -p "$TP/opus/src"
git -C "$WORK/up" archive --format=tar HEAD -- . \
  ':(exclude)dnn/torch' ':(exclude)dnn/training_tf2' ':(exclude)training' \
  ':(exclude)doc' ':(exclude).github' ':(exclude)scripts' ':(exclude)meson' \
  ':(exclude)cmake' ':(exclude).gitlab-ci.yml' ':(exclude).gitmodules' \
  | tar -x -C "$TP/opus/src"
for f in COPYING celt/celt.c silk/dec_API.c dnn/osce.c dnn/nnet.c include/opus.h \
         src/opus_decoder.c src/opus_encoder.c dnn/x86/nnet_avx2.c dnn/arm/nnet_neon.c \
         silk/x86/NSQ_del_dec_avx2.c silk/float/x86/inner_product_FLP_avx2.c celt/x86/pitch_avx.c; do
  [ -f "$TP/opus/src/$f" ] || { echo "::error::vendor-opus: expected file '$f' missing from the vendored tree" >&2; exit 1; }
done
cp "$README_SRC" "$TP/opus/README.chromium"
# Stage it: apply-series.sh dry-runs the series against the index.
git -C "$TP" add -A opus
echo "vendored: $(git -C "$TP" ls-files opus/src | wc -l | tr -d ' ') files under third_party/opus/src"
echo "::endgroup::"
