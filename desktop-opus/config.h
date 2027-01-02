/* Build configuration for the vendored libopus, desktop-opus addon.
 *
 * OURS, not upstream's — upstream generates this with autoconf, which this
 * build does not run (same reasoning as the private qaudion-desktop repo's
 * native/opus/config.h, which this file is a derivative of).
 *
 * Pinned Opus source: v1.6.1, commit 22244de5a79bd1d6d623c32e72bf1954b56235be
 * (https://github.com/xiph/opus, fetched by desktop-opus/fetch-opus-source.sh).
 * This is the EXACT commit the phone builds use (m150/README.md's pin table:
 * `third_party/opus/src` = 22244de5..., vendored by m150/ci/vendor-opus.sh),
 * so the desktop addon this repo builds conceals and enhances audio
 * identically to Android/iOS. If that pin ever moves for the phones, this one
 * moves with it - see desktop-opus/PINS.md.
 */
#ifndef QAUDION_OPUS_CONFIG_H
#define QAUDION_OPUS_CONFIG_H

#define CONFIG_H
#define PACKAGE_VERSION "1.6.1"

#define HAVE_LRINTF 1
#define HAVE_LRINT 1
#define HAVE_STDINT_H 1
#define HAVE_STDLIB_H 1
#define HAVE_STRING_H 1
#define HAVE_MEMORY_H 1

/* Float build — matches the private repo's native/opus/config.h (desktop is
 * not power-constrained; float path is faster and closer to reference on
 * x86-64). */
#define FLOATING_POINT 1
#define FLOAT_APPROX 1

/* MSVC has no C99 VLAs but does have alloca (malloc.h); everyone else gets
 * VAR_ARRAYS. Identical reasoning to the private repo's config.h. */
#ifdef _MSC_VER
#  define USE_ALLOCA 1
#else
#  define VAR_ARRAYS 1
#endif

#define ENABLE_HARDENING 1

/* x86-64: SIMD kernels with run-time CPU detection, the way Chromium builds
 * libopus for the phones' x64 targets (third_party/opus/BUILD.gn, and
 * m150/patches/P4a-opus-dnn-osce-build.patch for the DNN kernels). SSE and
 * SSE2 are part of x86-64 and presumed; SSE4.1 and AVX2 are picked at run time
 * (celt/x86/x86cpu.c, CPU_INFO_BY_C = the compiler's cpuid intrinsic), so a CPU
 * without AVX2 runs the SSE4.1/SSE2 kernels and one without SSE4.1 the SSE2
 * ones. Each ISA-specific file is compiled in its own target with its own flags
 * (binding.gyp: opus_sse41, opus_avx2); nothing else of the library is built
 * with them. Other architectures keep the plain-C build. */
#if defined(_M_X64) || defined(__x86_64__)
#  define OPUS_HAVE_RTCD 1
#  define CPU_INFO_BY_C 1
#  define OPUS_X86_MAY_HAVE_SSE 1
#  define OPUS_X86_MAY_HAVE_SSE2 1
#  define OPUS_X86_MAY_HAVE_SSE4_1 1
#  define OPUS_X86_MAY_HAVE_AVX2 1
#  define OPUS_X86_PRESUME_SSE 1
#  define OPUS_X86_PRESUME_SSE2 1
#endif

/* Deep PLC (FARGAN). Identical semantics to the private repo's addon:
 * compiled in here; the DECODER must still be set to complexity >= 5 at
 * runtime (opus_addon.cc) for it to engage. */
#define ENABLE_DEEP_PLC 1

/* Deep redundancy (DRED, RDO-VAE). Compiled in, and OFF until used: the encoder
 * adds earlier audio (up to one second) to each packet only after
 * OPUS_SET_DRED_DURATION (opus_addon.cc: Encoder.redundancy, default 0), and the
 * decoder rebuilds lost frames from a later packet through opus_dred_parse /
 * opus_dred_process / opus_decoder_dred_decode (opus_addon.cc: Decoder
 * offerRedundancy / recoverableFrames / decodeRecovered). Macro name is
 * xiph/opus's own (configure.ac --enable-dred; CMakeLists.txt OPUS_DRED), the
 * same the phone build defines (m150/patches/P24-opus-dred-build.patch). The
 * weights are dnn/dred_rdovae_{enc,dec,stats}_data.c (fetch-opus-dnn-weights.sh),
 * compiled in (no USE_WEIGHTS_FILE). No new CPU dispatch: the DRED networks run
 * through the same compute_linear dispatch as deep PLC (the dnn/x86 files). On the MSVC
 * pitfalls noted below: none of the DRED sources declares an empty struct or a
 * variable-length array, and their weight files honour DISABLE_DEBUG_FLOAT. */
#define ENABLE_DRED 1

/* OSCE (LACE / NoLACE) — the reason this addon exists. Compiled in as
 * arm64/x64-agnostic plain C (see the "No runtime CPU dispatch" note above);
 * engages at runtime when the decoder is set to complexity 6 (LACE) or 7
 * (NoLACE) — see opus_addon.cc. Macro name is xiph/opus's own
 * (configure.ac --enable-osce; CMakeLists.txt OPUS_OSCE), matched exactly to
 * the phone build's own patch (m150/patches/P4a-opus-dnn-osce-build.patch),
 * which is also where DISABLE_DEBUG_FLOAT below is explained. No OSCE-BWE:
 * libopus 1.6 adds a blind bandwidth extension to OSCE that is only used after
 * OPUS_SET_OSCE_BWE(1) (this addon never sends it), so DISABLE_BBWENET (below)
 * leaves the bbwenet network and its weights out, like the phone build. */
#define ENABLE_OSCE 1

/* OSCE-BWE (libopus 1.6): ENABLE_OSCE_BWE is NOT defined, so the decoder never
 * extends the band (it would need OPUS_SET_OSCE_BWE(1), which nothing here
 * sends). The bbwenet network itself IS compiled (dnn/bbwenet_data.c + its
 * weights, see fetch-opus-dnn-weights.sh): upstream's DISABLE_BBWENET leaves
 * osce_structs.h with an empty struct (OSCEBWEState), which MSVC rejects
 * (C2016), and the phone builds (clang) accept. Dead weight on a desktop. */

/* Without this, every dnn/*_data.c ALSO compiles a float copy of each int8
 * weight matrix and nnet.c runs the float "debug" inference path: ~4x the
 * weight footprint and a slower, non-default path the OSCE/deep-PLC
 * operating point was never measured with. All three upstream build systems
 * (configure.ac, CMakeLists.txt, meson) default this OFF; defining it
 * explicitly here means node-gyp's hand-rolled build (no configure/cmake/
 * meson to default it) does not silently pick the debug path instead. */
#define DISABLE_DEBUG_FLOAT 1

#endif /* QAUDION_OPUS_CONFIG_H */
