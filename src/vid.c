#include <vpx/vpx_encoder.h>
#include <vpx/vpx_decoder.h>
#include <vpx/vp8cx.h>
#include <vpx/vp8dx.h>
#include <string.h>
#include <stdlib.h>
#include "vid.h"

struct vid_enc {
	vpx_codec_ctx_t ctx;
	vpx_image_t img;          /* I420 staging */
	int w, h, fps;
	int64_t pts;
};
struct vid_dec {
	vpx_codec_ctx_t ctx;
};

static void bgra_to_i420(const uint8_t *s, int w, int h, vpx_image_t *im) {
	uint8_t *Y = im->planes[VPX_PLANE_Y];
	uint8_t *U = im->planes[VPX_PLANE_U];
	uint8_t *Vp = im->planes[VPX_PLANE_V];
	int sy = im->stride[VPX_PLANE_Y], su = im->stride[VPX_PLANE_U],
	    sv = im->stride[VPX_PLANE_V];
	for (int y = 0; y < h; y++) {
		const uint8_t *p = s + (size_t)y * w * 4;
		for (int x = 0; x < w; x++) {
			int b = p[0], g = p[1], r = p[2]; p += 4;
			Y[y * sy + x] = (uint8_t)(((66 * r + 129 * g + 25 * b + 128) >> 8) + 16);
		}
	}
	for (int y = 0; y < h / 2; y++) {
		const uint8_t *p = s + (size_t)(y * 2) * w * 4;
		for (int x = 0; x < w / 2; x++) {
			int b = p[0], g = p[1], r = p[2];   /* sample top-left of 2x2 */
			U[y * su + x]  = (uint8_t)(((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128);
			Vp[y * sv + x] = (uint8_t)(((112 * r - 94 * g - 18 * b + 128) >> 8) + 128);
			p += 8;
		}
	}
}
static void i420_to_bgra(const vpx_image_t *im, uint8_t *d, int w, int h) {
	const uint8_t *Y = im->planes[VPX_PLANE_Y];
	const uint8_t *U = im->planes[VPX_PLANE_U];
	const uint8_t *Vp = im->planes[VPX_PLANE_V];
	int sy = im->stride[VPX_PLANE_Y], su = im->stride[VPX_PLANE_U],
	    sv = im->stride[VPX_PLANE_V];
	for (int y = 0; y < h; y++) {
		uint8_t *p = d + (size_t)y * w * 4;
		for (int x = 0; x < w; x++) {
			int c = Y[y * sy + x] - 16;
			int dd = U[(y / 2) * su + x / 2] - 128;
			int e = Vp[(y / 2) * sv + x / 2] - 128;
			int r = (298 * c + 409 * e + 128) >> 8;
			int g = (298 * c - 100 * dd - 208 * e + 128) >> 8;
			int b = (298 * c + 516 * dd + 128) >> 8;
			p[0] = b < 0 ? 0 : b > 255 ? 255 : (uint8_t)b;
			p[1] = g < 0 ? 0 : g > 255 ? 255 : (uint8_t)g;
			p[2] = r < 0 ? 0 : r > 255 ? 255 : (uint8_t)r;
			p[3] = 0xff;
			p += 4;
		}
	}
}

/* ---- encoder ---- */
vid_enc *vid_enc_new(int w, int h, int fps, int kbps) {
	w &= ~1; h &= ~1;          /* I420 needs even dims */
	vid_enc *e = calloc(1, sizeof(*e));
	if (!e) return NULL;
	vpx_codec_enc_cfg_t cfg;
	if (vpx_codec_enc_config_default(vpx_codec_vp8_cx(), &cfg, 0)) { free(e); return NULL; }
	cfg.g_w = w; cfg.g_h = h;
	cfg.g_timebase.num = 1; cfg.g_timebase.den = fps;
	cfg.rc_target_bitrate = kbps;
	cfg.rc_end_usage = VPX_CBR;
	cfg.g_pass = VPX_RC_ONE_PASS;
	cfg.g_lag_in_frames = 0;                /* realtime: no lookahead */
	cfg.kf_mode = VPX_KF_AUTO;
	cfg.kf_max_dist = fps * 5;              /* keyframe at least every 5s */
	cfg.g_threads = 4;
	cfg.g_error_resilient = VPX_ERROR_RESILIENT_DEFAULT;
	if (vpx_codec_enc_init(&e->ctx, vpx_codec_vp8_cx(), &cfg, 0)) { free(e); return NULL; }
	vpx_codec_control(&e->ctx, VP8E_SET_CPUUSED, 8);   /* fastest realtime */
	if (!vpx_img_alloc(&e->img, VPX_IMG_FMT_I420, w, h, 16)) {
		vpx_codec_destroy(&e->ctx); free(e); return NULL;
	}
	e->w = w; e->h = h; e->fps = fps; e->pts = 0;
	return e;
}

int vid_enc_frame(vid_enc *e, const uint8_t *bgra, int force_key,
                  uint8_t *out, int cap, int *is_key) {
	if (!e) return -1;
	bgra_to_i420(bgra, e->w, e->h, &e->img);
	vpx_enc_frame_flags_t fl = force_key ? VPX_EFLAG_FORCE_KF : 0;
	if (vpx_codec_encode(&e->ctx, &e->img, e->pts++, 1, fl, VPX_DL_REALTIME))
		return -2;
	vpx_codec_iter_t it = NULL;
	const vpx_codec_cx_pkt_t *pkt;
	int n = 0;
	while ((pkt = vpx_codec_get_cx_data(&e->ctx, &it))) {
		if (pkt->kind != VPX_CODEC_CX_FRAME_PKT) continue;
		if ((int)pkt->data.frame.sz > cap) return -3;
		memcpy(out, pkt->data.frame.buf, pkt->data.frame.sz);
		n = (int)pkt->data.frame.sz;
		if (is_key) *is_key = !!(pkt->data.frame.flags & VPX_FRAME_IS_KEY);
	}
	return n;
}

void vid_enc_del(vid_enc *e) {
	if (!e) return;
	vpx_img_free(&e->img);
	vpx_codec_destroy(&e->ctx);
	free(e);
}

vid_dec *vid_dec_new(void) {
	vid_dec *d = calloc(1, sizeof(*d));
	if (!d) return NULL;
	if (vpx_codec_dec_init(&d->ctx, vpx_codec_vp8_dx(), NULL, 0)) {
		free(d); return NULL;
	}
	return d;
}

int vid_dec_frame(vid_dec *d, const uint8_t *data, int len,
                  uint8_t *out, int out_cap, int *w, int *h) {
	if (!d) return -1;
	if (vpx_codec_decode(&d->ctx, data, (unsigned)len, NULL, 0)) return -2;
	vpx_codec_iter_t it = NULL;
	vpx_image_t *im = vpx_codec_get_frame(&d->ctx, &it);
	if (!im) return 0;
	int iw = (int)im->d_w, ih = (int)im->d_h;
	/* capacity check BEFORE any write: oversized stream cannot overflow */
	if (iw > VID_MAX_W || ih > VID_MAX_H) return -3;
	if ((int64_t)iw * ih * 4 > out_cap) return -3;
	i420_to_bgra(im, out, iw, ih);
	*w = iw; *h = ih;
	return 1;
}

void vid_dec_del(vid_dec *d) {
	if (!d) return;
	vpx_codec_destroy(&d->ctx);
	free(d);
}
