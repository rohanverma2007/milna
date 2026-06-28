#import <Foundation/Foundation.h>
#include <VideoToolbox/VideoToolbox.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "vid.h"

#define VLOG(...) do { fprintf(stderr, "[milna vid] " __VA_ARGS__); fputc('\n', stderr); } while (0)

struct vid_enc {
	VTCompressionSessionRef sess;
	int w, h, fps;
	int64_t pts;
	/* per-call output staging, filled by the compression callback */
	uint8_t *out; int out_cap; int out_len; int out_key;
};

static void put_nalu(struct vid_enc *e, const uint8_t *p, size_t n) {
	if (e->out_len < 0) return;
	if (e->out_len + 4 + (int)n > e->out_cap) { e->out_len = -1; return; }
	static const uint8_t sc[4] = { 0, 0, 0, 1 };
	memcpy(e->out + e->out_len, sc, 4);
	memcpy(e->out + e->out_len + 4, p, n);
	e->out_len += 4 + (int)n;
}

static void enc_cb(void *refcon, void *src, OSStatus status,
                   VTEncodeInfoFlags flags, CMSampleBufferRef sb) {
	(void)src; (void)flags;
	struct vid_enc *e = refcon;
	if (status != noErr || !sb || !CMSampleBufferDataIsReady(sb)) return;

	int key = 0;
	CFArrayRef att = CMSampleBufferGetSampleAttachmentsArray(sb, false);
	if (att && CFArrayGetCount(att)) {
		CFDictionaryRef d = CFArrayGetValueAtIndex(att, 0);
		key = !CFDictionaryContainsKey(d, kCMSampleAttachmentKey_NotSync);
	} else key = 1;
	e->out_key = key;

	if (key) {   /* SPS+PPS in-band on keyframes */
		CMFormatDescriptionRef fd = CMSampleBufferGetFormatDescription(sb);
		const uint8_t *ps; size_t pn; size_t cnt = 0;
		CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fd, 0, NULL, NULL,
		                                                   &cnt, NULL);
		for (size_t i = 0; i < cnt; i++)
			if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(
			        fd, i, &ps, &pn, NULL, NULL) == noErr)
				put_nalu(e, ps, pn);
	}

	CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sb);
	size_t total; char *data;
	if (CMBlockBufferGetDataPointer(bb, 0, NULL, &total, &data) != noErr)
		return;
	size_t off = 0;
	while (off + 4 <= total) {     /* AVCC -> annex-b */
		uint32_t n = ((uint8_t)data[off] << 24) | ((uint8_t)data[off+1] << 16)
		           | ((uint8_t)data[off+2] << 8) | (uint8_t)data[off+3];
		off += 4;
		if (off + n > total) break;
		put_nalu(e, (const uint8_t *)data + off, n);
		off += n;
	}
}

vid_enc *vid_enc_new(int w, int h, int fps, int kbps) {
	w &= ~1; h &= ~1;
	struct vid_enc *e = calloc(1, sizeof(*e));
	if (!e) return NULL;

	CFMutableDictionaryRef src = CFDictionaryCreateMutable(NULL, 2,
	    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	int fmt = kCVPixelFormatType_32BGRA;
	CFNumberRef nfmt = CFNumberCreate(NULL, kCFNumberIntType, &fmt);
	CFDictionarySetValue(src, kCVPixelBufferPixelFormatTypeKey, nfmt);
	CFRelease(nfmt);

	OSStatus st = VTCompressionSessionCreate(NULL, w, h,
	    kCMVideoCodecType_H264, NULL, src, NULL, enc_cb, e, &e->sess);
	CFRelease(src);
	if (st != noErr) {
		VLOG("VTCompressionSessionCreate: %d", (int)st);
		free(e); return NULL;
	}

#define SETP(k, v) VTSessionSetProperty(e->sess, k, v)
	SETP(kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
	SETP(kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
	SETP(kVTCompressionPropertyKey_ProfileLevel,
	     kVTProfileLevel_H264_High_AutoLevel);
	int br = kbps * 1000;
	CFNumberRef nbr = CFNumberCreate(NULL, kCFNumberIntType, &br);
	SETP(kVTCompressionPropertyKey_AverageBitRate, nbr); CFRelease(nbr);
	int kf = fps * 10;
	CFNumberRef nkf = CFNumberCreate(NULL, kCFNumberIntType, &kf);
	SETP(kVTCompressionPropertyKey_MaxKeyFrameInterval, nkf); CFRelease(nkf);
	CFNumberRef nfps = CFNumberCreate(NULL, kCFNumberIntType, &fps);
	SETP(kVTCompressionPropertyKey_ExpectedFrameRate, nfps); CFRelease(nfps);
	int cap_bytes = (kbps * 1000 / 8) * 3 / 2, cap_win = 1;
	const void *vals[] = {
		CFNumberCreate(NULL, kCFNumberIntType, &cap_bytes),
		CFNumberCreate(NULL, kCFNumberIntType, &cap_win) };
	CFArrayRef limits = CFArrayCreate(NULL, vals, 2, &kCFTypeArrayCallBacks);
	SETP(kVTCompressionPropertyKey_DataRateLimits, limits);
	CFRelease(vals[0]); CFRelease(vals[1]); CFRelease(limits);
#undef SETP

	VTCompressionSessionPrepareToEncodeFrames(e->sess);
	e->w = w; e->h = h; e->fps = fps;
	VLOG("hw encoder up: %dx%d@%d %dkbps (h264/videotoolbox)", w, h, fps, kbps);
	return e;
}

int vid_enc_frame(vid_enc *e, const uint8_t *bgra, int force_key,
                  uint8_t *out, int cap, int *is_key) {
	if (!e) return -1;

	CVPixelBufferPoolRef pool = VTCompressionSessionGetPixelBufferPool(e->sess);
	if (!pool) return -2;
	CVPixelBufferRef pb = NULL;
	if (CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &pb) != kCVReturnSuccess)
		return -2;
	CVPixelBufferLockBaseAddress(pb, 0);
	uint8_t *dst = CVPixelBufferGetBaseAddress(pb);
	size_t stride = CVPixelBufferGetBytesPerRow(pb);
	for (int y = 0; y < e->h; y++)
		memcpy(dst + y * stride, bgra + (size_t)y * e->w * 4, (size_t)e->w * 4);
	CVPixelBufferUnlockBaseAddress(pb, 0);

	e->out = out; e->out_cap = cap; e->out_len = 0; e->out_key = 0;
	CFDictionaryRef props = NULL;
	if (force_key) {
		const void *k[1] = { kVTEncodeFrameOptionKey_ForceKeyFrame };
		const void *v[1] = { kCFBooleanTrue };
		props = CFDictionaryCreate(NULL, k, v, 1,
		    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	}
	OSStatus st = VTCompressionSessionEncodeFrame(e->sess, pb,
	    CMTimeMake(e->pts++, e->fps), kCMTimeInvalid, props, NULL, NULL);
	if (props) CFRelease(props);
	CVPixelBufferRelease(pb);
	if (st != noErr) return -3;
	VTCompressionSessionCompleteFrames(e->sess, kCMTimeInvalid);
	if (e->out_len < 0) return -4;
	if (is_key) *is_key = e->out_key;
	return e->out_len;
}

void vid_enc_del(vid_enc *e) {
	if (!e) return;
	VTCompressionSessionInvalidate(e->sess);
	CFRelease(e->sess);
	free(e);
}

struct vid_dec {
	VTDecompressionSessionRef sess;
	CMVideoFormatDescriptionRef fd;
	uint8_t sps[256], pps[256];
	size_t sps_n, pps_n;
	uint8_t *out; int out_cap; int got, w, h;
};

static void dec_cb(void *refcon, void *src, OSStatus status,
                   VTDecodeInfoFlags flags, CVImageBufferRef img,
                   CMTime pts, CMTime dur) {
	(void)src; (void)flags; (void)pts; (void)dur;
	struct vid_dec *d = refcon;
	if (status != noErr || !img) return;
	CVPixelBufferRef pb = (CVPixelBufferRef)img;
	int w = (int)CVPixelBufferGetWidth(pb), h = (int)CVPixelBufferGetHeight(pb);
	if ((int64_t)w * h * 4 > d->out_cap) return;
	CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
	const uint8_t *s = CVPixelBufferGetBaseAddress(pb);
	size_t stride = CVPixelBufferGetBytesPerRow(pb);
	for (int y = 0; y < h; y++)
		memcpy(d->out + (size_t)y * w * 4, s + y * stride, (size_t)w * 4);
	CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
	d->w = w; d->h = h; d->got = 1;
}

static int dec_make_session(struct vid_dec *d) {
	if (d->sess) {
		VTDecompressionSessionInvalidate(d->sess);
		CFRelease(d->sess); d->sess = NULL;
	}
	if (d->fd) { CFRelease(d->fd); d->fd = NULL; }

	const uint8_t *ps[2] = { d->sps, d->pps };
	size_t pn[2] = { d->sps_n, d->pps_n };
	if (CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, 2, ps, pn,
	        4, &d->fd) != noErr)
		return -1;

	CFMutableDictionaryRef attrs = CFDictionaryCreateMutable(NULL, 2,
	    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	int fmt = kCVPixelFormatType_32BGRA;
	CFNumberRef nfmt = CFNumberCreate(NULL, kCFNumberIntType, &fmt);
	CFDictionarySetValue(attrs, kCVPixelBufferPixelFormatTypeKey, nfmt);
	CFRelease(nfmt);

	VTDecompressionOutputCallbackRecord cb = { dec_cb, d };
	OSStatus st = VTDecompressionSessionCreate(NULL, d->fd, NULL, attrs,
	                                           &cb, &d->sess);
	CFRelease(attrs);
	if (st != noErr) { VLOG("VTDecompressionSessionCreate: %d", (int)st); return -2; }
	return 0;
}

vid_dec *vid_dec_new(void) {
	return calloc(1, sizeof(struct vid_dec));
}

int vid_dec_frame(vid_dec *d, const uint8_t *data, int len,
                  uint8_t *out, int out_cap, int *w, int *h) {
	if (!d) return -1;

	/* split annex-b; harvest sps/pps; collect vcl nalus */
	const uint8_t *vcl[64]; size_t vcln[64]; int nvcl = 0;
	int i = 0, need_new_session = 0;
	while (i + 4 <= len) {
		int sc = -1, scl = 0;
		for (int j = i; j + 3 <= len; j++) {
			if (data[j] == 0 && data[j+1] == 0) {
				if (data[j+2] == 1) { sc = j; scl = 3; break; }
				if (j + 4 <= len && data[j+2] == 0 && data[j+3] == 1) {
					sc = j; scl = 4; break;
				}
			}
		}
		if (sc < 0) break;
		int s = sc + scl;
		int e = len;
		for (int j = s; j + 3 <= len; j++) {
			if (data[j] == 0 && data[j+1] == 0 &&
			    (data[j+2] == 1 || (j + 4 <= len && data[j+2] == 0 && data[j+3] == 1))) {
				e = j; break;
			}
		}
		size_t n = (size_t)(e - s);
		int type = data[s] & 0x1f;
		if (type == 7 && n <= sizeof(d->sps)) {
			if (n != d->sps_n || memcmp(d->sps, data + s, n)) {
				memcpy(d->sps, data + s, n); d->sps_n = n; need_new_session = 1;
			}
		} else if (type == 8 && n <= sizeof(d->pps)) {
			if (n != d->pps_n || memcmp(d->pps, data + s, n)) {
				memcpy(d->pps, data + s, n); d->pps_n = n; need_new_session = 1;
			}
		} else if ((type == 1 || type == 5) && nvcl < 64) {
			vcl[nvcl] = data + s; vcln[nvcl] = n; nvcl++;
		}
		i = e;
	}

	if ((!d->sess || need_new_session) && d->sps_n && d->pps_n)
		if (dec_make_session(d) != 0) return -2;
	if (!d->sess || !nvcl) return 0;

	size_t total = 0;
	for (int k = 0; k < nvcl; k++) total += 4 + vcln[k];
	uint8_t *avcc = malloc(total);
	if (!avcc) return -3;
	size_t off = 0;
	for (int k = 0; k < nvcl; k++) {
		uint32_t n = (uint32_t)vcln[k];
		avcc[off] = n >> 24; avcc[off+1] = n >> 16;
		avcc[off+2] = n >> 8; avcc[off+3] = n;
		memcpy(avcc + off + 4, vcl[k], n);
		off += 4 + n;
	}

	CMBlockBufferRef bb = NULL;
	if (CMBlockBufferCreateWithMemoryBlock(NULL, avcc, total, kCFAllocatorMalloc,
	        NULL, 0, total, 0, &bb) != noErr) {
		free(avcc); return -3;
	}
	CMSampleBufferRef sb = NULL;
	size_t ssz = total;
	if (CMSampleBufferCreate(NULL, bb, true, NULL, NULL, d->fd, 1, 0, NULL, 1,
	        &ssz, &sb) != noErr) {
		CFRelease(bb); return -3;
	}

	d->out = out; d->out_cap = out_cap; d->got = 0;
	VTDecompressionSessionDecodeFrame(d->sess, sb, 0, NULL, NULL);
	VTDecompressionSessionWaitForAsynchronousFrames(d->sess);
	CFRelease(sb); CFRelease(bb);

	if (!d->got) return 0;
	*w = d->w; *h = d->h;
	return 1;
}

void vid_dec_del(vid_dec *d) {
	if (!d) return;
	if (d->sess) { VTDecompressionSessionInvalidate(d->sess); CFRelease(d->sess); }
	if (d->fd) CFRelease(d->fd);
	free(d);
}
