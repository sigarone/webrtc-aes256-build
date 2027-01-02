# desktop-opus pins

| What | Value |
|---|---|
| `xiph/opus` source commit | `22244de5a79bd1d6d623c32e72bf1954b56235be` (tag `v1.6.1`) |
| Opus DNN weights tarball | `https://media.xiph.org/opus/models/opus_data-a5177ec6fb7d15058e99e57029746100121f68e4890b1467d4094aa336b6013e.tar.gz` |
| Opus DNN weights sha256 | `a5177ec6fb7d15058e99e57029746100121f68e4890b1467d4094aa336b6013e` |

## Why this exact commit (v1.6.1)

The pin is the release `v1.6.1` of `xiph/opus`: tag `v1.6.1` resolves to commit
`22244de5a79bd1d6d623c32e72bf1954b56235be`, and the release's `autogen.sh`
passes the weights sha256 above to `dnn/download_model.sh`. It is the same
commit and the same weights the phone builds use (`m150/README.md` pin table;
`m150/ci/vendor-opus.sh` puts that commit into `third_party/opus/src`), so the
desktop's deep-PLC and OSCE behaviour (model version, codec fixes, LACE and
NoLACE revisions) cannot drift from what Android and iOS run. Until
2026-12-09 both used `55513e81` (v1.5.2-84) with the `160753e9...` weights.

Verified on 2026-12-09:
- `git rev-parse v1.6.1^{commit}` in a clone of `https://github.com/xiph/opus`
  gives `22244de5a79bd1d6d623c32e72bf1954b56235be`; `55513e81` is its ancestor.
- The weights tarball was downloaded in full (134,674,421 bytes) and its
  sha256 matched `a5177ec6fb7d15058e99e57029746100121f68e4890b1467d4094aa336b6013e`.
  Its members include every file of `fetch-opus-dnn-weights.sh`'s
  `ALLOWED_MEMBERS` (the DRED weights and `dnn/bbwenet_data.[ch]` among them), plus the
  lossgen files and the `.pth` checkpoints the script does not extract.
- The library source lists of 1.6 are those of `55513e81` except
  `dnn/bbwenet_data.c` (`lpcnet_sources.mk`); the DRED files are `DRED_SOURCES` of the same list; `binding.gyp` was compiled and
  linked against the v1.6.1 tree with this directory's `config.h` and the new
  weights.

One local fix: `fetch-opus-source.sh` restores the v1.5.2 SILK bit budget in `src/opus_encoder.c` (the same line as `m150/patches/P4c`; upstream f383ea82 made SILK-only 60 ms CBR packets with FEC worse, PESQ-WB up to -0.8), failing if the line is not found exactly once.

What 1.6 adds that this addon does not use: OSCE-BWE (a blind bandwidth extension
that only runs after `OPUS_SET_OSCE_BWE(1)`, which nothing here sends) -
`ENABLE_OSCE_BWE` is not defined. Unlike the phone build (`m150/patches/P4a`,
`DISABLE_BBWENET`), the addon compiles the bbwenet network and extracts its
weights: with `DISABLE_BBWENET`, `dnn/osce_structs.h` has an empty struct that
MSVC rejects (C2016; the first osce-2 build failed on it). QEXT stays off. Deep
redundancy (DRED) is on since `desktop-opus-dred-1`: `ENABLE_DRED` in `config.h`, the eight files
of xiph/opus's `DRED_SOURCES` in `binding.gyp` (the same the phone build lists, P24), and the
three DRED weight files from the same tarball. It is off until a caller sets the encoder's
`redundancy` (default 0). Checked on the v1.6.1 sources for the MSVC pitfalls above: none of the
DRED files declares an empty struct or a variable-length array, and their weight files honour
`DISABLE_DEBUG_FLOAT`. Not compiled with MSVC anywhere but in CI.

## Source-file provenance (why nothing here was copied from a private repo)

- `opus/` (all of `celt/`, `silk/`, `src/`, `dnn/*.c`/`*.h` EXCEPT the
  `*_data.[ch]` weight files) is fetched fresh from
  `https://github.com/xiph/opus` at the pinned commit by
  `fetch-opus-source.sh`, which runs in `build-desktop-opus.yml`'s `build`
  job — it is not, and must never become, a copy of qaudion-desktop's own
  `native/opus/`.
- `dnn/*_data.[ch]` (the trained weights) come from the media.xiph.org
  tarball above, via `fetch-opus-dnn-weights.sh` (itself a verbatim copy of
  this same repo's `m150/fetch-opus-dnn-weights.sh` — see that file's
  header).
- `opus_addon.cc`, `binding.gyp`, `index.cjs`, `config.h` in this directory
  are original files written for this repo (derived in structure from
  qaudion-desktop's private `native/opus_addon.cc` / `binding.gyp` /
  `index.cjs` / `native/opus/config.h`, which are themselves original
  Node-API glue the owner's team wrote — NOT libopus source — audited before
  writing these copies to confirm they contain no call IDs, device IDs,
  hostnames, IPs, tokens or other private-repo internals; they don't, being
  a Node-API wrapper over a public codec library).

## Re-deriving these pins

If the phone builds (`m150/README.md`) ever re-pin `third_party/opus/src`,
update `DEFAULT_OPUS_COMMIT` in `fetch-opus-source.sh` and re-copy
`m150/fetch-opus-dnn-weights.sh` here, in the same change, so desktop and
phones never silently drift onto different Opus revisions.
