/* opusbench.c - encode, decode and time libopus the way the apps' WebRTC configures it:
 * 48 kHz mono, 60 ms frames, VOIP, 32 kbit/s CBR, in-band FEC with a 10% loss assumption, DTX off,
 * encoder complexity 9, decoder complexity 7 (OSCE NoLACE; 5 = deep PLC only, 4 = neither).
 * One binary per libopus under test (see build-variant.py); the python driver compares them.
 *
 *   opusbench info
 *   opusbench enc <in.s16> <out.pkt> [maxbw: fb|swb|wb|mb|nb]       packets: u16 length + bytes
 *   opusbench dec <in.pkt> <lossmask> <out.s16> [complexity]         lossmask: file of '0'/'1' per packet, or '-' for none
 *   opusbench scan <in.pkt>                                          one line per packet: length, bandwidth, mode, frames, samples, lbrr
 *   opusbench cpu <in.s16> <rounds> [maxbw]                         one JSON line: microseconds per 60 ms frame
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdint.h>
#include <opus.h>

#define FS 48000
#define FRAME 2880
#define MAXPKT 1500

static int bw_of(const char *s) {
  if (!s || !strcmp(s, "fb")) return OPUS_BANDWIDTH_FULLBAND;
  if (!strcmp(s, "swb")) return OPUS_BANDWIDTH_SUPERWIDEBAND;
  if (!strcmp(s, "wb")) return OPUS_BANDWIDTH_WIDEBAND;
  if (!strcmp(s, "mb")) return OPUS_BANDWIDTH_MEDIUMBAND;
  return OPUS_BANDWIDTH_NARROWBAND;
}

static OpusEncoder *mk_enc(int maxbw) {
  int err;
  OpusEncoder *e = opus_encoder_create(FS, 1, getenv("OB_APP") && atoi(getenv("OB_APP")) ? OPUS_APPLICATION_AUDIO : OPUS_APPLICATION_VOIP, &err);
  if (!e) { fprintf(stderr, "encoder create %d\n", err); exit(2); }
  opus_encoder_ctl(e, OPUS_SET_BITRATE(getenv("OB_BR") ? atoi(getenv("OB_BR")) : 32000));
  opus_encoder_ctl(e, OPUS_SET_VBR(0));
  /* OB_CPLX, OB_FEC, OB_LOSS, OB_BR (bit/s), OB_APP (1 = AUDIO) override the wire policy for experiments */
  opus_encoder_ctl(e, OPUS_SET_COMPLEXITY(getenv("OB_CPLX") ? atoi(getenv("OB_CPLX")) : 9));
  opus_encoder_ctl(e, OPUS_SET_INBAND_FEC(getenv("OB_FEC") ? atoi(getenv("OB_FEC")) : 1));
  opus_encoder_ctl(e, OPUS_SET_PACKET_LOSS_PERC(getenv("OB_LOSS") ? atoi(getenv("OB_LOSS")) : 10));
  opus_encoder_ctl(e, OPUS_SET_DTX(0));
  opus_encoder_ctl(e, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
  opus_encoder_ctl(e, OPUS_SET_MAX_BANDWIDTH(maxbw));
  return e;
}

static OpusDecoder *mk_dec(int cplx) {
  int err;
  OpusDecoder *d = opus_decoder_create(FS, 1, &err);
  if (!d) { fprintf(stderr, "decoder create %d\n", err); exit(2); }
  if (opus_decoder_ctl(d, OPUS_SET_COMPLEXITY(cplx)) != OPUS_OK) { fprintf(stderr, "decoder complexity ctl failed\n"); exit(2); }
  return d;
}

static int16_t *read_pcm(const char *p, long *n) {
  FILE *f = fopen(p, "rb"); if (!f) { perror(p); exit(2); }
  fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
  int16_t *b = malloc(sz + 2); if (fread(b, 1, sz, f) != (size_t)sz) exit(2); fclose(f);
  *n = sz / 2; return b;
}

static double now_us(void) {
  struct timespec t; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t); return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

static int cmpd(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }
static double pct(double *v, int n, double p) { qsort(v, n, sizeof(double), cmpd); return v[(int)((n - 1) * p)]; }

int main(int argc, char **argv) {
  if (argc < 2) return 1;
  if (!strcmp(argv[1], "info")) {
#ifdef BENCH_ARM_RTCD
    /* the arch libopus picked on this CPU: 3 = NEON kernels, 4 = NEON + dot product */
    extern int opus_select_arch(void);
    printf("{\"version\":\"%s\",\"arm_arch\":%d}\n", opus_get_version_string(), opus_select_arch());
#else
    printf("{\"version\":\"%s\"}\n", opus_get_version_string());
#endif
    return 0;
  }
  if (!strcmp(argv[1], "enc") && argc >= 4) {
    long n; int16_t *pcm = read_pcm(argv[2], &n);
    OpusEncoder *e = mk_enc(bw_of(argc > 4 ? argv[4] : "fb"));
    FILE *o = fopen(argv[3], "wb"); unsigned char pk[MAXPKT];
    for (long i = 0; i + FRAME <= n; i += FRAME) {
      int r = opus_encode(e, pcm + i, FRAME, pk, MAXPKT);
      if (r < 0) { fprintf(stderr, "encode error %d\n", r); return 3; }
      uint16_t l = (uint16_t)r; fwrite(&l, 2, 1, o); fwrite(pk, 1, r, o);
    }
    fclose(o); return 0;
  }
  if (!strcmp(argv[1], "dec") && argc >= 5) {
    FILE *f = fopen(argv[2], "rb"); if (!f) { perror(argv[2]); return 2; }
    static unsigned char *pk[100000]; static int len[100000]; int np = 0; uint16_t l;
    while (fread(&l, 2, 1, f) == 1) { pk[np] = malloc(l); if (fread(pk[np], 1, l, f) != l) return 2; len[np++] = l; }
    fclose(f);
    char *lost = calloc(np + 1, 1);
    if (strcmp(argv[3], "-")) { FILE *m = fopen(argv[3], "rb"); if (!m) { perror(argv[3]); return 2; } for (int i = 0; i < np; i++) { int c = fgetc(m); lost[i] = (c == '1'); } fclose(m); }
    int cplx = argc > 5 ? atoi(argv[5]) : 7;
    OpusDecoder *d = mk_dec(cplx);
    FILE *o = fopen(argv[4], "wb"); int16_t out[FRAME];
    for (int i = 0; i < np; i++) {
      int r;
      if (!lost[i]) r = opus_decode(d, pk[i], len[i], out, FRAME, 0);
      else if (i + 1 < np && !lost[i + 1] && opus_packet_has_lbrr(pk[i + 1], len[i + 1]) == 1) r = opus_decode(d, pk[i + 1], len[i + 1], out, FRAME, 1);
      else r = opus_decode(d, NULL, 0, out, FRAME, 0);
      if (r != FRAME) { fprintf(stderr, "decode returned %d at packet %d\n", r, i); return 3; }
      fwrite(out, 2, FRAME, o);
    }
    fclose(o); return 0;
  }
  if (!strcmp(argv[1], "scan") && argc >= 3) {
    FILE *f = fopen(argv[2], "rb"); if (!f) { perror(argv[2]); return 2; }
    unsigned char pk[MAXPKT]; uint16_t l; int i = 0;
    while (fread(&l, 2, 1, f) == 1) {
      if (fread(pk, 1, l, f) != l) return 2;
      int toc = pk[0], cfg = toc >> 3;
      const char *mode = cfg < 12 ? "silk" : cfg < 16 ? "hybrid" : "celt";
      printf("{\"i\":%d,\"len\":%d,\"bw\":%d,\"mode\":\"%s\",\"frames\":%d,\"samples\":%d,\"lbrr\":%d}\n", i++, l, opus_packet_get_bandwidth(pk),
             mode, opus_packet_get_nb_frames(pk, l), opus_packet_get_nb_samples(pk, l, FS), opus_packet_has_lbrr(pk, l));
    }
    return 0;
  }
  if (!strcmp(argv[1], "cpu") && argc >= 4) {
    long n; int16_t *pcm = read_pcm(argv[2], &n); int rounds = atoi(argv[3]);
    int maxbw = bw_of(argc > 4 ? argv[4] : "fb");
    int nf = (int)(n / FRAME); if (nf < 5) return 2;
    double *te = malloc(sizeof(double) * nf * rounds), *td = malloc(sizeof(double) * nf * rounds),
           *tp = malloc(sizeof(double) * nf * rounds), *tf = malloc(sizeof(double) * nf * rounds);
    int ne = 0, nd = 0, np2 = 0, nf2 = 0; unsigned char pk[MAXPKT]; int16_t out[FRAME];
    for (int r = 0; r < rounds; r++) {
      OpusEncoder *e = mk_enc(maxbw); OpusDecoder *dd = mk_dec(7);
      unsigned char (*pkts)[MAXPKT] = malloc((size_t)nf * MAXPKT); int *pl = malloc(nf * sizeof(int));
      for (int i = 0; i < nf; i++) {
        double t0 = now_us(); int k = opus_encode(e, pcm + (long)i * FRAME, FRAME, pk, MAXPKT); double t1 = now_us();
        if (k < 0) return 3; te[ne++] = t1 - t0; memcpy(pkts[i], pk, k); pl[i] = k;
      }
      for (int i = 0; i < nf; i++) {
        if (i % 10 == 4) {   /* a lost packet: FEC from the next packet when it has LBRR, else concealment */
          if (i + 1 < nf && opus_packet_has_lbrr(pkts[i + 1], pl[i + 1]) == 1) {
            double t0 = now_us(); opus_decode(dd, pkts[i + 1], pl[i + 1], out, FRAME, 1); double t1 = now_us(); tf[nf2++] = t1 - t0;
          } else {
            double t0 = now_us(); opus_decode(dd, NULL, 0, out, FRAME, 0); double t1 = now_us(); tp[np2++] = t1 - t0;
          }
        } else {
          double t0 = now_us(); opus_decode(dd, pkts[i], pl[i], out, FRAME, 0); double t1 = now_us(); td[nd++] = t1 - t0;
        }
      }
      free(pkts); free(pl); opus_encoder_destroy(e); opus_decoder_destroy(dd);
    }
    printf("{\"version\":\"%s\",\"frames\":%d,\"enc_us_median\":%.1f,\"enc_us_p90\":%.1f,\"dec_us_median\":%.1f,\"dec_us_p90\":%.1f,"
           "\"plc_us_median\":%.1f,\"fec_us_median\":%.1f}\n", opus_get_version_string(), nf * rounds,
           pct(te, ne, .5), pct(te, ne, .9), pct(td, nd, .5), pct(td, nd, .9), np2 ? pct(tp, np2, .5) : -1.0, nf2 ? pct(tf, nf2, .5) : -1.0);
    return 0;
  }
  fprintf(stderr, "usage: see header\n"); return 1;
}
