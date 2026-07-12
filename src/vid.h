#ifndef VID_H
#define VID_H
#include <stddef.h>
#include <stdint.h>

#define VID_MAX_W 3840
#define VID_MAX_H 2160

typedef struct vid_enc vid_enc;
typedef struct vid_dec vid_dec;

vid_enc *vid_enc_new(int w, int h, int fps, int kbps);
int  vid_enc_frame(vid_enc *e, const uint8_t *bgra, int force_key,
	uint8_t *out, int cap, int *is_key);
void vid_enc_del(vid_enc *e);

vid_dec *vid_dec_new(void);
int  vid_dec_frame(vid_dec *d, const uint8_t *data, int len,
	uint8_t *out, int out_cap, int *w, int *h);
void vid_dec_del(vid_dec *d);

void vid_nv12_to_bgra(const uint8_t *Y, int ystride, const uint8_t *UV,
	int uvstride, int w, int h, uint8_t *dst);

static inline void bgra_half(const uint8_t *src, int w, int h, uint8_t *dst) {
	for (int y = 0; y < h / 2; y++) {
		const uint8_t *r0 = src + (size_t)(y * 2) * w * 4;
		const uint8_t *r1 = r0 + (size_t)w * 4;
		uint8_t *d = dst + (size_t)y * (w / 2) * 4;
		for (int x = 0; x < w / 2; x++) {
			const uint8_t *a = r0 + x * 8, *b = a + 4;
			const uint8_t *c = r1 + x * 8, *e = c + 4;
			for (int k = 0; k < 4; k++)
				d[x * 4 + k] = (uint8_t)((a[k] + b[k] + c[k] + e[k]) >> 2);
		}
	}
}

#endif
