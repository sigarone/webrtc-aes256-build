#!/bin/bash
# test-gates-windows.sh - self-test for the windows mode of m150/gates.sh against a
# synthetic COFF archive (no real webrtc.lib needed). Builds a minimal x64 archive
# that carries the literal strings and mangled names the gates look for, runs the
# happy path (every gate including G14 passes), then negative cases proving that
# G3 (the Q-AUDION self-check lines, among them the ones of the companion targets that
# the packaging merges into the library: frame cryptor, presealed relay) and G14 (deep
# redundancy, stand-alone codec, engine redundancy API) fail closed when one of their
# signals is missing.
#
#   bash m150/ci/test-gates-windows.sh
set -u
HERE=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)   # m150/
GATES="$HERE/gates.sh"
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT INT TERM
fail=0

PY=""
for cand in python3 python; do
  if command -v "$cand" >/dev/null 2>&1 && "$cand" -c 'pass' >/dev/null 2>&1; then PY=$(command -v "$cand"); break; fi
done
[ -n "$PY" ] || { echo "no working python3/python found - cannot build the fixtures" >&2; exit 2; }

# An llvm-nm is looked for by gates.sh (G4/G5 on windows only need the raw scan, but
# resolve_nm must not pick up something broken): none is offered, as in a bare sandbox.

DNN="$T/dnn"; mkdir -p "$DNN"
cat > "$DNN/plc_data.c" <<'EOF'
#include "plc_data.h"
const WeightArray plcmodel_arrays[] = { {0} };
static const float plc_dense_in_weights_float[4] = {0,0,0,0};
EOF
cat > "$DNN/fargan_data.c" <<'EOF'
#include "fargan_data.h"
const WeightArray fargan_arrays[] = { {0} };
EOF
cat > "$DNN/lace_data.c" <<'EOF'
const WeightArray lacelayers_arrays[] = {
    {"lace_af1_kernel_bias",  0, 4, lace_af1_kernel_bias},
    {0}
};
EOF
cat > "$DNN/nolace_data.c" <<'EOF'
const WeightArray nolacelayers_arrays[] = {
    {"nolace_af1_kernel_bias",  0, 4, nolace_af1_kernel_bias},
    {0}
};
EOF
cat > "$DNN/dred_rdovae_enc_data.c" <<'EOF'
const WeightArray rdovaeenc_arrays[] = {
    {"enc_dense1_bias",  0, 4, enc_dense1_bias},
    {0}
};
EOF
cat > "$DNN/dred_rdovae_dec_data.c" <<'EOF'
const WeightArray rdovaedec_arrays[] = {
    {"dec_dense1_bias",  0, 4, dec_dense1_bias},
    {0}
};
EOF
cat > "$DNN/dred_rdovae_stats_data.c" <<'EOF'
const opus_uint8 dred_latent_quant_scales_q8[400] = {
0};
EOF
SSLH="$T/ssl.h"; printf '#define SSL_GROUP_X25519_MLKEM1024 1\n' > "$SSLH"

# make_stage <dir> [omit...]: a staged directory (webrtc.lib + include/). Each omit word
# removes one signal: std-sym, std-header, dred-enc, dred-stats, tuning-sym, tuning-header,
# and the G3 log lines g3-replay, g3-presealed, g3-strict, g3-plp, g3-enc-lib (g3-companions =
# the three lines whose code sits in a companion target, as in a library built without the
# merge). The word export-std instead ADDS a linker directive exporting a stand-alone codec
# symbol.
make_stage() {
  d=$1; shift
  mkdir -p "$d/include/rtc_base" "$d/include/modules/audio_coding/codecs/opus"
  "$PY" - "$d" "$@" <<'PYEOF'
import os, struct, sys
d, omit = sys.argv[1], set(sys.argv[2:])
S = []
def s(*xs): S.extend(xs)
# G1-G4, G11 (as the other platforms)
if 'g3-companions' in omit: omit |= {'g3-replay', 'g3-presealed', 'g3-strict'}
s('Failed to derive HkdfSha256 key from secret.', 'Q-AUDION dtls', 'Q-AUDION opus-dec', 'Q-AUDION opus-enc',
  'transport=strict',
  'plcmodel_arrays', 'fargan_arrays', 'plc_dense_in_weights_float',
  'libopus 1.6.1', 'lace_af1_kernel_bias', 'nolace_af1_kernel_bias')
# G3: the log lines, each with the source that carries it (on Windows: replay and strict-frames
# are in frame_crypto_transformer.cc and presealed-relay in presealed_audio_relay.cc, both
# companion targets; the others are in the opus and DTLS code of the `webrtc` target)
for key, lit in (('g3-enc-lib', 'Q-AUDION opus-enc lib='), ('g3-plp', 'Q-AUDION opus-plp'),
                 ('g3-replay', 'Q-AUDION frame-replay drop dup='), ('g3-presealed', 'Q-AUDION presealed-relay drop'),
                 ('g3-strict', 'Q-AUDION strict-frames drop')):
    if key not in omit: s(lit)
# G8 (P8 + P15)
for fn in ('SetOpusEncoderComplexity', 'SetOpusDecoderComplexity', 'SetOpusMinPacketLossPercent',
           'RaiseTransportLevel', 'TransportLevel'):
    s('?%s@qaudion@webrtc@@YAXXZ' % fn)
s('?SetRequireDtlsPqc@qaudion@webrtc@@YAX_N@Z')
# G14
if 'dred-enc' not in omit: s('enc_dense1_bias', 'dec_dense1_bias')
if 'dred-stats' not in omit: s('dred_latent_quant_scales_q8')
s('opus_dred_parse', 'opus_dred_process', 'opus_decoder_dred_decode')
if 'export-std' in omit: s('/EXPORT:?Create@OpusStandalone@webrtc@@SA?AV?$unique_ptr@VOpusStandalone@webrtc@@@std@@XZ')
if 'std-sym' not in omit:
    for n in ('Create', 'Encode', 'Decode', 'OfferRedundancy', 'RecoverableFrames', 'DecodeRecovered', 'EncoderSet'):
        s('?%s@OpusStandalone@webrtc@@QEAAHXZ' % n)
    s('?OpusStandaloneBuildInfo@webrtc@@YA?AUOpusStandaloneInfo@1@XZ')
if 'tuning-sym' not in omit:
    for fn in ('SetOpusDredDuration', 'OpusDredDuration', 'SetOpusDredReceive', 'OpusDredReceive',
               'OpusDredTx', 'OpusDredRx', 'OpusDredStats', 'SetOpusDredBuildInfo'):
        s('?%s@qaudion@webrtc@@YAXXZ' % fn)
payload = b''.join(x.encode() + b'\0' for x in S)
payload += b'\0' * max(0, 6_000_000 - len(payload))
def member(name, body):
    hdr = ('%-16s%-12s%-6s%-6s%-8s%-10d`\n' % (name, '0', '0', '0', '100644', len(body))).encode()
    assert len(hdr) == 60
    out = hdr + body
    return out + (b'\n' if len(body) & 1 else b'')
arch = b'!<arch>\n'
arch += member('a0.obj/', struct.pack('<H', 0x8664) + b'\0' * 18 + payload)
for i in range(1, 140):
    arch += member('a%d.obj/' % i, struct.pack('<H', 0x8664) + b'\0' * 30)
open(os.path.join(d, 'webrtc.lib'), 'wb').write(arch)

qh = ['namespace webrtc { namespace qaudion {']
for fn in ('SetOpusEncoderComplexity', 'SetOpusDecoderComplexity', 'SetOpusMinPacketLossPercent',
           'RaiseTransportLevel', 'TransportLevel'):
    qh.append('void %s();' % fn)
qh.append('void SetRequireDtlsPqc(bool required);')
if 'tuning-header' not in omit:
    for fn in ('SetOpusDredDuration', 'OpusDredDuration', 'SetOpusDredReceive', 'OpusDredReceive',
               'OpusDredTx', 'OpusDredRx', 'OpusDredStats', 'SetOpusDredBuildInfo'):
        qh.append('void %s();' % fn)
qh.append('}}')
open(os.path.join(d, 'include', 'rtc_base', 'qaudion_tuning.h'), 'w').write('\n'.join(qh) + '\n')
if 'std-header' not in omit:
    open(os.path.join(d, 'include', 'modules', 'audio_coding', 'codecs', 'opus', 'opus_standalone.h'), 'w').write(
        'constexpr int kOpusStandaloneRequireRedundancy = 1;\n'
        'OpusStandaloneInfo OpusStandaloneBuildInfo();\n'
        'class OpusStandalone { int OfferRedundancy(); int RecoverableFrames(); int DecodeRecovered(); };\n')
PYEOF
}

expect() { # name want cmd...
  name=$1; want=$2; shift 2
  out=$("$@" 2>&1); rc=$?
  if [ "$rc" -eq "$want" ]; then echo "ok   - $name (rc=$rc)"; else echo "FAIL - $name: rc=$rc want=$want"; echo "$out" | sed 's/^/       /' | tail -20; fail=1; fi
}
expect_gate() { # name gate cmd...
  name=$1; gate=$2; shift 2
  out=$("$@" 2>&1); rc=$?
  if [ "$rc" -eq 1 ] && printf '%s' "$out" | grep -q "gates: $gate"; then echo "ok   - $name (rc=1, $gate)"; else echo "FAIL - $name: rc=$rc, wanted rc=1 from $gate"; echo "$out" | sed 's/^/       /' | tail -20; fail=1; fi
}

echo "=== windows happy path ==="
make_stage "$T/good"
expect "windows: all gates pass, G14 included" 0 bash "$GATES" windows plain "$T/good" "$DNN" "$SSLH"
out=$(bash "$GATES" windows plain "$T/good" "$DNN" "$SSLH" 2>&1 | grep -c 'gates: G14 ok')
if [ "$out" -eq 1 ]; then echo "ok   - G14 ran and reported ok"; else echo "FAIL - G14 did not report ok"; fail=1; fi

echo "=== windows negatives ==="
for case in "g3-presealed:the presealed relay line is missing (its target was never built or merged)" \
            "g3-replay:the frame-replay line is missing" \
            "g3-strict:the strict-frames line is missing" \
            "g3-plp:the loss-policy line is missing" \
            "g3-enc-lib:the opus-enc lib= line is missing" \
            "g3-companions:every line of the companion targets is missing (a library built without the merge)"; do
  k=${case%%:*}; msg=${case#*:}
  make_stage "$T/bad-$k" "$k"
  expect_gate "G3 catches: $msg" G3 bash "$GATES" windows plain "$T/bad-$k" "$DNN" "$SSLH"
done
for case in "std-sym:the stand-alone codec symbols are not in the library" \
            "std-header:opus_standalone.h is not shipped" \
            "dred-enc:the redundancy network weights are missing" \
            "dred-stats:the redundancy statistics table is missing" \
            "tuning-sym:the engine redundancy API is not in the library" \
            "tuning-header:the engine redundancy API is not declared" \
            "export-std:a stand-alone codec symbol is exported (/EXPORT: directive)"; do
  k=${case%%:*}; msg=${case#*:}
  make_stage "$T/bad-$k" "$k"
  expect_gate "G14 catches: $msg" G14 bash "$GATES" windows plain "$T/bad-$k" "$DNN" "$SSLH"
done

[ "$fail" -eq 0 ] && echo "ALL OK" || echo "SOME TESTS FAILED"
exit "$fail"
