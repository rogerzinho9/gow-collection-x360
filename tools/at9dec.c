/* at9dec <in.at9>: the PCM (s16, interleaved) to stdout, the channel count to stderr (tools/make_dub.py measures the
 * Vita's lines with it). Build: gcc -O2 -Ithird_party/libatrac9 -o at9dec tools/at9dec.c third_party/libatrac9/*.c -lm */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "libatrac9.h"
int main(int argc, char **argv)
{
	FILE *f = fopen(argv[1], "rb"); if (!f) return 1;
	fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
	unsigned char *b = malloc(n); if (fread(b, 1, n, f) != (size_t)n) return 1; fclose(f);
	long o = 12, data = -1, dlen = 0; unsigned char cfg[4] = {0};
	while (o + 8 <= n) {
		uint32_t sz = b[o+4] | b[o+5] << 8 | b[o+6] << 16 | (uint32_t)b[o+7] << 24;
		if (!memcmp(b + o, "fmt ", 4)) memcpy(cfg, b + o + 8 + 44, 4);
		if (!memcmp(b + o, "data", 4)) { data = o + 8; dlen = sz; break; }
		o += 8 + sz + (sz & 1);
	}
	if (data < 0) return 2;
	void *h = Atrac9GetHandle();
	if (Atrac9InitDecoder(h, cfg)) return 3;
	Atrac9CodecInfo ci; Atrac9GetCodecInfo(h, &ci);
	fprintf(stderr, "%d\n", ci.channels);
	short *pcm = malloc(sizeof(short) * ci.frameSamples * ci.channels);
	long p = data, end = data + dlen; if (end > n) end = n;
	while (p + ci.superframeSize <= end) {
		for (int k = 0; k < ci.framesInSuperframe; ++k) {
			int used = 0;
			if (Atrac9Decode(h, b + p, pcm, &used)) return 0;
			fwrite(pcm, sizeof(short) * ci.channels, ci.frameSamples, stdout);
			p += used;
		}
	}
	return 0;
}
