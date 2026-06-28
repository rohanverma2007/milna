#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <initguid.h>
#include <windows.h>
#include <mfapi.h>
#include <mftransform.h>
#include <mferror.h>
#include <wmcodecdsp.h>
#include <codecapi.h>

DEFINE_GUID(MILNA_AVLowLatencyMode,
    0x9c27891a, 0xed7a, 0x40e1, 0x88, 0xe8, 0xb2, 0x27, 0x27, 0xa0, 0x24, 0xee);
DEFINE_GUID(MILNA_AVEncVideoForceKeyFrame,
    0x2c0cf8be, 0x05ae, 0x4641, 0xa4, 0xf8, 0x3b, 0x53, 0xd8, 0xda, 0x59, 0xf5);

static HRESULT attr_set_2x32(IMFAttributes *a, const GUID *k,
                             UINT32 hi, UINT32 lo) {
	return IMFAttributes_SetUINT64(a, k, ((UINT64)hi << 32) | lo);
}
static void attr_get_2x32(IMFAttributes *a, const GUID *k,
                          UINT32 *hi, UINT32 *lo) {
	UINT64 v = 0;
	IMFAttributes_GetUINT64(a, k, &v);
	*hi = (UINT32)(v >> 32); *lo = (UINT32)v;
}
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "vid.h"

#define VLOG(...) do { fprintf(stderr, "[milna vid] " __VA_ARGS__); fputc('\n', stderr); } while (0)

static void mf_init_once(void) {
	static int done;
	if (done) return;
	CoInitializeEx(NULL, COINIT_MULTITHREADED);
	MFStartup(MF_VERSION, MFSTARTUP_LITE);
	done = 1;
}

static void bgra_to_nv12(const uint8_t *src, int w, int h, uint8_t *dst) {
	uint8_t *Y = dst, *UV = dst + (size_t)w * h;
	for (int y = 0; y < h; y++) {
		const uint8_t *r = src + (size_t)y * w * 4;
		uint8_t *yr = Y + (size_t)y * w;
		for (int x = 0; x < w; x++) {
			int B = r[x * 4], G = r[x * 4 + 1], R = r[x * 4 + 2];
			yr[x] = (uint8_t)(((66 * R + 129 * G + 25 * B + 128) >> 8) + 16);
		}
	}
	for (int y = 0; y < h / 2; y++) {
		const uint8_t *r0 = src + (size_t)(y * 2) * w * 4;
		uint8_t *uv = UV + (size_t)y * w;
		for (int x = 0; x < w / 2; x++) {
			int B = r0[x * 8], G = r0[x * 8 + 1], R = r0[x * 8 + 2];
			uv[x * 2]     = (uint8_t)(((-38 * R - 74 * G + 112 * B + 128) >> 8) + 128);
			uv[x * 2 + 1] = (uint8_t)(((112 * R - 94 * G - 18 * B + 128) >> 8) + 128);
		}
	}
}

static void nv12_to_bgra(const uint8_t *Y, int ystride,
                         const uint8_t *UV, int uvstride,
                         int w, int h, uint8_t *dst) {
	for (int y = 0; y < h; y++) {
		const uint8_t *yr = Y + (size_t)y * ystride;
		const uint8_t *uv = UV + (size_t)(y / 2) * uvstride;
		uint8_t *d = dst + (size_t)y * w * 4;
		for (int x = 0; x < w; x++) {
			int c = yr[x] - 16;
			int u = uv[(x & ~1)] - 128, v = uv[(x & ~1) + 1] - 128;
			int r = (298 * c + 409 * v + 128) >> 8;
			int g = (298 * c - 100 * u - 208 * v + 128) >> 8;
			int b = (298 * c + 516 * u + 128) >> 8;
			d[x * 4]     = (uint8_t)(b < 0 ? 0 : b > 255 ? 255 : b);
			d[x * 4 + 1] = (uint8_t)(g < 0 ? 0 : g > 255 ? 255 : g);
			d[x * 4 + 2] = (uint8_t)(r < 0 ? 0 : r > 255 ? 255 : r);
			d[x * 4 + 3] = 0xff;
		}
	}
}

static IMFSample *mk_sample(const uint8_t *data, DWORD len,
                            LONGLONG t100ns, LONGLONG dur100ns) {
	IMFMediaBuffer *buf = NULL; IMFSample *s = NULL;
	if (FAILED(MFCreateMemoryBuffer(len, &buf))) return NULL;
	BYTE *p; DWORD max;
	if (SUCCEEDED(IMFMediaBuffer_Lock(buf, &p, &max, NULL))) {
		memcpy(p, data, len);
		IMFMediaBuffer_Unlock(buf);
		IMFMediaBuffer_SetCurrentLength(buf, len);
	}
	if (FAILED(MFCreateSample(&s))) { IMFMediaBuffer_Release(buf); return NULL; }
	IMFSample_AddBuffer(s, buf);
	IMFMediaBuffer_Release(buf);
	IMFSample_SetSampleTime(s, t100ns);
	IMFSample_SetSampleDuration(s, dur100ns);
	return s;
}

struct vid_enc {
	IMFTransform *mft;
	ICodecAPI *capi;
	int hw;
	IMFMediaEventGenerator *evgen;
	IMFSample *osample;        /* reused output sample (no per-frame alloc) */
	IMFMediaBuffer *obuffer;
	DWORD obuf_cap;
	int w, h, fps;
	int64_t pts;
	uint8_t *nv12;
	uint8_t *seqhdr; UINT32 seqhdr_n;
};

vid_enc *vid_enc_new(int w, int h, int fps, int kbps) {
	mf_init_once();
	w &= ~1; h &= ~1;
	struct vid_enc *e = calloc(1, sizeof(*e));
	if (!e) return NULL;
	e->hw = 0;
	{
		MFT_REGISTER_TYPE_INFO oti = { MFMediaType_Video, MFVideoFormat_H264 };
		IMFActivate **acts = NULL; UINT32 nact = 0;
		UINT32 flags = MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_ASYNCMFT |
		               MFT_ENUM_FLAG_SORTANDFILTER;
		if (SUCCEEDED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, flags,
		        NULL, &oti, &acts, &nact)) && nact) {
			for (UINT32 i = 0; i < nact && !e->mft; i++) {
				if (SUCCEEDED(IMFActivate_ActivateObject(acts[i],
				        &IID_IMFTransform, (void **)&e->mft))) {
					WCHAR nm[128] = {0}; UINT32 nl = 0;
					IMFActivate_GetString(acts[i],
					    &MFT_FRIENDLY_NAME_Attribute, nm, 128, &nl);
					VLOG("hw h264 encoder: %ls", nm);
					e->hw = 1;
				}
				IMFActivate_Release(acts[i]);
			}
			for (UINT32 i = 0; i < nact; i++) ; /* released above on use */
			CoTaskMemFree(acts);
		}
	}
	if (!e->mft) {   /* software fallback (every windows, incl. VMs) */
		if (FAILED(CoCreateInstance(&CLSID_CMSH264EncoderMFT, NULL,
		        CLSCTX_INPROC_SERVER, &IID_IMFTransform, (void **)&e->mft))) {
			VLOG("h264 encoder mft unavailable");
			free(e); return NULL;
		}
		VLOG("sw h264 encoder (no hardware mft found)");
	}
	/* an async hardware MFT must be unlocked before use */
	if (e->hw) {
		IMFAttributes *a = NULL;
		if (SUCCEEDED(IMFTransform_GetAttributes(e->mft, &a))) {
			IMFAttributes_SetUINT32(a, &MF_TRANSFORM_ASYNC_UNLOCK, 1);
			IMFAttributes_Release(a);
		}
	}

	IMFTransform_QueryInterface(e->mft, &IID_ICodecAPI, (void **)&e->capi);
	if (e->capi) {
		VARIANT v; VariantInit(&v);
		v.vt = VT_UI4; v.ulVal = 1;
		ICodecAPI_SetValue(e->capi, &MILNA_AVLowLatencyMode, &v);
	}

	IMFMediaType *ot = NULL;
	MFCreateMediaType(&ot);
	IMFMediaType_SetGUID(ot, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
	IMFMediaType_SetGUID(ot, &MF_MT_SUBTYPE, &MFVideoFormat_H264);
	IMFMediaType_SetUINT32(ot, &MF_MT_AVG_BITRATE, (UINT32)(kbps * 1000));
	attr_set_2x32((IMFAttributes *)ot, &MF_MT_FRAME_SIZE,
	              (UINT32)w, (UINT32)h);
	attr_set_2x32((IMFAttributes *)ot, &MF_MT_FRAME_RATE, (UINT32)fps, 1);
	attr_set_2x32((IMFAttributes *)ot, &MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
	IMFMediaType_SetUINT32(ot, &MF_MT_INTERLACE_MODE,
	                       MFVideoInterlace_Progressive);
	IMFMediaType_SetUINT32(ot, &MF_MT_MPEG2_PROFILE,
	                       eAVEncH264VProfile_Main);
	HRESULT hr = IMFTransform_SetOutputType(e->mft, 0, ot, 0);
	IMFMediaType_Release(ot);
	if (FAILED(hr)) { VLOG("enc SetOutputType: 0x%lx", hr); goto fail; }

	IMFMediaType *it = NULL;
	MFCreateMediaType(&it);
	IMFMediaType_SetGUID(it, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
	IMFMediaType_SetGUID(it, &MF_MT_SUBTYPE, &MFVideoFormat_NV12);
	attr_set_2x32((IMFAttributes *)it, &MF_MT_FRAME_SIZE,
	              (UINT32)w, (UINT32)h);
	attr_set_2x32((IMFAttributes *)it, &MF_MT_FRAME_RATE, (UINT32)fps, 1);
	IMFMediaType_SetUINT32(it, &MF_MT_INTERLACE_MODE,
	                       MFVideoInterlace_Progressive);
	hr = IMFTransform_SetInputType(e->mft, 0, it, 0);
	IMFMediaType_Release(it);
	if (FAILED(hr)) { VLOG("enc SetInputType: 0x%lx", hr); goto fail; }

	e->nv12 = malloc((size_t)w * h * 3 / 2);
	if (!e->nv12) goto fail;

	if (e->hw)
		IMFTransform_QueryInterface(e->mft, &IID_IMFMediaEventGenerator,
		                            (void **)&e->evgen);
	IMFTransform_ProcessMessage(e->mft, MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
	IMFTransform_ProcessMessage(e->mft, MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
	e->w = w; e->h = h; e->fps = fps;
	VLOG("encoder up: %dx%d@%d %dkbps (h264/mediafoundation)", w, h, fps, kbps);
	return e;
fail:
	if (e->capi) ICodecAPI_Release(e->capi);
	IMFTransform_Release(e->mft);
	free(e->nv12); free(e);
	return NULL;
}

static int enc_drain(struct vid_enc *e, uint8_t *out, int cap, int *is_key) {
	int total = 0;
	for (;;) {
		MFT_OUTPUT_STREAM_INFO osi = {0};
		IMFTransform_GetOutputStreamInfo(e->mft, 0, &osi);
		DWORD need = osi.cbSize ? osi.cbSize : 1024 * 1024;

		if (e->obuf_cap < need) {
			if (e->obuffer) IMFMediaBuffer_Release(e->obuffer);
			if (e->osample) IMFSample_Release(e->osample);
			e->obuffer = NULL; e->osample = NULL;
			if (FAILED(MFCreateMemoryBuffer(need, &e->obuffer))) return total;
			if (FAILED(MFCreateSample(&e->osample))) {
				IMFMediaBuffer_Release(e->obuffer); e->obuffer = NULL;
				return total;
			}
			IMFSample_AddBuffer(e->osample, e->obuffer);
			e->obuf_cap = need;
		}
		IMFMediaBuffer_SetCurrentLength(e->obuffer, 0);
		MFT_OUTPUT_DATA_BUFFER odb = {0};
		odb.pSample = e->osample;
		DWORD status = 0;
		HRESULT hr = IMFTransform_ProcessOutput(e->mft, 0, 1, &odb, &status);
		if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT)
			return total;
		if (FAILED(hr)) {
			VLOG("enc ProcessOutput: 0x%lx", hr);
			return total ? total : -1;
		}
		UINT32 clean = 0;
		IMFSample_GetUINT32(odb.pSample, &MFSampleExtension_CleanPoint, &clean);
		IMFMediaBuffer *got = NULL;
		IMFSample_ConvertToContiguousBuffer(odb.pSample, &got);
		if (got) {
			BYTE *p; DWORD len = 0, max;
			if (SUCCEEDED(IMFMediaBuffer_Lock(got, &p, &max, &len))) {
				int has_sps = (len > 4 && (p[4] & 0x1f) == 7);
				if (clean && !has_sps && !e->seqhdr) {
					/* fetch SPS/PPS once from the negotiated type */
					IMFMediaType *cur = NULL;
					if (SUCCEEDED(IMFTransform_GetOutputCurrentType(
					        e->mft, 0, &cur))) {
						UINT8 *blob = NULL; UINT32 bn = 0;
						if (SUCCEEDED(IMFMediaType_GetAllocatedBlob(cur,
						        &MF_MT_MPEG_SEQUENCE_HEADER, &blob, &bn)) && bn) {
							e->seqhdr = malloc(bn);
							if (e->seqhdr) {
								memcpy(e->seqhdr, blob, bn);
								e->seqhdr_n = bn;
							}
							CoTaskMemFree(blob);
						}
						IMFMediaType_Release(cur);
					}
				}
				if (clean && !has_sps && e->seqhdr &&
				    total + (int)e->seqhdr_n <= cap) {
					memcpy(out + total, e->seqhdr, e->seqhdr_n);
					total += (int)e->seqhdr_n;
				}
				if (total + (int)len <= cap) {
					memcpy(out + total, p, len);
					total += (int)len;
				}
				IMFMediaBuffer_Unlock(got);
				if (clean && is_key) *is_key = 1;
			}
			IMFMediaBuffer_Release(got);
		}
	}
}

int vid_enc_frame(vid_enc *e, const uint8_t *bgra, int force_key,
                  uint8_t *out, int cap, int *is_key) {
	if (!e) return -1;
	if (is_key) *is_key = 0;
	if (force_key && e->capi) {
		VARIANT v; VariantInit(&v);
		v.vt = VT_UI4; v.ulVal = 1;
		ICodecAPI_SetValue(e->capi, &MILNA_AVEncVideoForceKeyFrame, &v);
	}
	bgra_to_nv12(bgra, e->w, e->h, e->nv12);
	LONGLONG dur = 10000000LL / e->fps;
	IMFSample *s = mk_sample(e->nv12, (DWORD)((size_t)e->w * e->h * 3 / 2),
	                         e->pts * dur, dur);
	if (!s) return -2;
	e->pts++;

	if (e->evgen) {            /* async hardware MFT: event-driven */
		int got_out = 0, fed = 0, total = 0, guard = 0;
		while (!got_out && guard++ < 16) {
			IMFMediaEvent *ev = NULL;
			if (FAILED(IMFMediaEventGenerator_GetEvent(e->evgen, 0, &ev)))
				break;
			MediaEventType mt = 0;
			IMFMediaEvent_GetType(ev, &mt);
			IMFMediaEvent_Release(ev);
			if (mt == METransformNeedInput && !fed) {
				IMFTransform_ProcessInput(e->mft, 0, s, 0);
				fed = 1;
			} else if (mt == METransformHaveOutput) {
				int k = enc_drain(e, out + total, cap - total, is_key);
				if (k > 0) { total += k; got_out = 1; }
			}
		}
		IMFSample_Release(s);
		return total;
	}

	HRESULT hr = IMFTransform_ProcessInput(e->mft, 0, s, 0);
	IMFSample_Release(s);
	if (FAILED(hr)) { VLOG("enc ProcessInput: 0x%lx", hr); return -3; }
	return enc_drain(e, out, cap, is_key);
}

void vid_enc_del(vid_enc *e) {
	if (!e) return;
	if (e->obuffer) IMFMediaBuffer_Release(e->obuffer);
	if (e->osample) IMFSample_Release(e->osample);
	if (e->evgen) IMFMediaEventGenerator_Release(e->evgen);
	if (e->capi) ICodecAPI_Release(e->capi);
	IMFTransform_Release(e->mft);
	free(e->nv12); free(e->seqhdr); free(e);
}

struct vid_dec {
	IMFTransform *mft;
	int out_w, out_h;        /* display size (aperture-cropped) */
	int buf_w, buf_h;        /* coded size */
	int64_t pts;
	int started;
	IMFSample *osample;      /* reused output sample */
	IMFMediaBuffer *obuffer;
	DWORD obuf_cap;
};

static int dec_negotiate_output(struct vid_dec *d) {
	IMFMediaType *ot = NULL;
	for (DWORD i = 0; SUCCEEDED(IMFTransform_GetOutputAvailableType(
	        d->mft, 0, i, &ot)); i++) {
		GUID sub;
		if (SUCCEEDED(IMFMediaType_GetGUID(ot, &MF_MT_SUBTYPE, &sub)) &&
		    IsEqualGUID(&sub, &MFVideoFormat_NV12)) {
			if (FAILED(IMFTransform_SetOutputType(d->mft, 0, ot, 0))) {
				IMFMediaType_Release(ot); return -1;
			}
			UINT32 w = 0, h = 0;
			attr_get_2x32((IMFAttributes *)ot, &MF_MT_FRAME_SIZE, &w, &h);
			d->buf_w = (int)w; d->buf_h = (int)h;
			d->out_w = (int)w; d->out_h = (int)h;
			MFVideoArea area;
			if (SUCCEEDED(IMFMediaType_GetBlob(ot,
			        &MF_MT_MINIMUM_DISPLAY_APERTURE,
			        (UINT8 *)&area, sizeof(area), NULL))) {
				d->out_w = area.Area.cx;
				d->out_h = area.Area.cy;
			}
			IMFMediaType_Release(ot);
			return 0;
		}
		IMFMediaType_Release(ot);
		ot = NULL;
	}
	return -1;
}

vid_dec *vid_dec_new(void) {
	mf_init_once();
	struct vid_dec *d = calloc(1, sizeof(*d));
	if (!d) return NULL;
	if (FAILED(CoCreateInstance(&CLSID_CMSH264DecoderMFT, NULL,
	        CLSCTX_INPROC_SERVER, &IID_IMFTransform, (void **)&d->mft))) {
		VLOG("h264 decoder mft unavailable");
		free(d); return NULL;
	}
	IMFAttributes *at = NULL;
	if (SUCCEEDED(IMFTransform_GetAttributes(d->mft, &at))) {
		IMFAttributes_SetUINT32(at, &MF_LOW_LATENCY, 1);
		IMFAttributes_Release(at);
	}
	IMFMediaType *it = NULL;
	MFCreateMediaType(&it);
	IMFMediaType_SetGUID(it, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
	IMFMediaType_SetGUID(it, &MF_MT_SUBTYPE, &MFVideoFormat_H264);
	HRESULT hr = IMFTransform_SetInputType(d->mft, 0, it, 0);
	IMFMediaType_Release(it);
	if (FAILED(hr)) {
		VLOG("dec SetInputType: 0x%lx", hr);
		IMFTransform_Release(d->mft); free(d); return NULL;
	}
	dec_negotiate_output(d);   /* may succeed only after first frames */
	return d;
}

int vid_dec_frame(vid_dec *d, const uint8_t *data, int len,
                  uint8_t *out, int out_cap, int *w, int *h) {
	if (!d) return -1;
	if (!d->started) {
		IMFTransform_ProcessMessage(d->mft,
		    MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
		IMFTransform_ProcessMessage(d->mft,
		    MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
		d->started = 1;
	}
	IMFSample *s = mk_sample(data, (DWORD)len, d->pts * 666666LL, 666666LL);
	if (!s) return -2;
	d->pts++;
	HRESULT hr = IMFTransform_ProcessInput(d->mft, 0, s, 0);
	IMFSample_Release(s);
	if (FAILED(hr) && hr != MF_E_NOTACCEPTING) return -3;

	for (;;) {
		if (d->buf_w == 0 && dec_negotiate_output(d) != 0) return 0;
		DWORD need = (DWORD)((size_t)d->buf_w * d->buf_h * 3 / 2);
		if (d->obuf_cap < need) {
			if (d->obuffer) IMFMediaBuffer_Release(d->obuffer);
			if (d->osample) IMFSample_Release(d->osample);
			d->obuffer = NULL; d->osample = NULL;
			if (FAILED(MFCreateSample(&d->osample)) ||
			    FAILED(MFCreateMemoryBuffer(need, &d->obuffer))) {
				if (d->osample) { IMFSample_Release(d->osample); d->osample = NULL; }
				return -2;
			}
			IMFSample_AddBuffer(d->osample, d->obuffer);
			d->obuf_cap = need;
		}
		IMFMediaBuffer_SetCurrentLength(d->obuffer, 0);
		MFT_OUTPUT_DATA_BUFFER odb = {0};
		odb.pSample = d->osample;
		DWORD status = 0;
		hr = IMFTransform_ProcessOutput(d->mft, 0, 1, &odb, &status);
		if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
			d->buf_w = 0;
			if (dec_negotiate_output(d) != 0) return 0;
			continue;
		}
		if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT)
			return 0;
		if (FAILED(hr))
			return -3;
		/* got a picture */
		int ok = 0;
		if ((int64_t)d->out_w * d->out_h * 4 <= out_cap) {
			IMFMediaBuffer *got = NULL;
			IMFSample_ConvertToContiguousBuffer(odb.pSample, &got);
			if (got) {
				BYTE *p; DWORD blen = 0, bmax;
				if (SUCCEEDED(IMFMediaBuffer_Lock(got, &p, &bmax, &blen))) {
					const uint8_t *Y = p;
					const uint8_t *UV = p + (size_t)d->buf_w * d->buf_h;
					nv12_to_bgra(Y, d->buf_w, UV, d->buf_w,
					             d->out_w, d->out_h, out);
					IMFMediaBuffer_Unlock(got);
					*w = d->out_w; *h = d->out_h;
					ok = 1;
				}
				IMFMediaBuffer_Release(got);
			}
		}
		return ok;
	}
}

void vid_dec_del(vid_dec *d) {
	if (!d) return;
	if (d->obuffer) IMFMediaBuffer_Release(d->obuffer);
	if (d->osample) IMFSample_Release(d->osample);
	IMFTransform_Release(d->mft);
	free(d);
}
