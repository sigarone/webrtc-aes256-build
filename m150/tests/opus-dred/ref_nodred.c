/* Cross-check tool built against a libopus WITHOUT DRED: encodes the test
 * signal with the wire configuration (DRED never requested) and decodes the
 * packet files written by `dred_recovery_test dump`. The shell script then
 * compares the results byte for byte with what the DRED build produced. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "opus.h"

#define FS 48000
#define FRAME 2880

static int16_t *read_pcm(const char *path, size_t *n) {
  FILE *f = fopen(path, "rb");
  if (!f) { perror(path); exit(2); }
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  fseek(f, 0, SEEK_SET);
  int16_t *p = malloc(sz);
  if (fread(p, 1, sz, f) != (size_t)sz) exit(2);
  fclose(f);
  *n = sz / 2;
  return p;
}

static void decode_file(const char *in, const char *out) {
  FILE *f = fopen(in, "rb");
  FILE *o = fopen(out, "wb");
  int err;
  OpusDecoder *dec = opus_decoder_create(FS, 1, &err);
  opus_decoder_ctl(dec, OPUS_SET_COMPLEXITY(7));
  uint32_t len;
  unsigned char pk[4000];
  int16_t pcm[FRAME];
  while (fread(&len, 4, 1, f) == 1) {
    if (len > sizeof pk || fread(pk, 1, len, f) != len) exit(2);
    int n = opus_decode(dec, pk, (opus_int32)len, pcm, FRAME, 0);
    if (n != FRAME) { fprintf(stderr, "decode %d\n", n); exit(2); }
    fwrite(pcm, 2, n, o);
  }
  fclose(f); fclose(o);
  opus_decoder_destroy(dec);
}

int main(int argc, char **argv) {
  if (argc != 2) return 2;
  char path[1024], path2[1024];
  size_t n;
  snprintf(path, sizeof path, "%s/signal.pcm", argv[1]);
  int16_t *sig = read_pcm(path, &n);
  int err;
  OpusEncoder *enc = opus_encoder_create(FS, 1, OPUS_APPLICATION_VOIP, &err);
  opus_encoder_ctl(enc, OPUS_SET_BITRATE(32000));
  opus_encoder_ctl(enc, OPUS_SET_VBR(0));
  opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY(9));
  opus_encoder_ctl(enc, OPUS_SET_INBAND_FEC(0));
  opus_encoder_ctl(enc, OPUS_SET_PACKET_LOSS_PERC(10));
  snprintf(path, sizeof path, "%s/ref_packets_off.bin", argv[1]);
  FILE *o = fopen(path, "wb");
  for (size_t i = 0; i + FRAME <= n; i += FRAME) {
    unsigned char pk[1500];
    int len = opus_encode(enc, sig + i, FRAME, pk, sizeof pk);
    if (len < 0) exit(2);
    uint32_t l = (uint32_t)len;
    fwrite(&l, 4, 1, o);
    fwrite(pk, 1, len, o);
  }
  fclose(o);
  snprintf(path, sizeof path, "%s/packets_on.bin", argv[1]);
  snprintf(path2, sizeof path2, "%s/ref_dec_on.pcm", argv[1]);
  decode_file(path, path2);
  snprintf(path, sizeof path, "%s/packets_off.bin", argv[1]);
  snprintf(path2, sizeof path2, "%s/ref_dec_off.pcm", argv[1]);
  decode_file(path, path2);
  printf("libopus %s (no DRED) ok\n", opus_get_version_string());
  return 0;
}
