#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "cam.h"
#include "vid.h"
#include "net.h"
#include "milna.h"

#define CAM_FPS     12
#define CAM_KBPS    350
#define CAM_KBPS_LO 100

#define CLOG(...) do { fprintf(stderr, "[milna cam] " __VA_ARGS__); fputc('\n', stderr); } while (0)

static struct {
	HANDLE th;
	volatile int run, active;
} C;

/* NV12 (camera native) -> BGRA. cameras commonly deliver NV12 or YUY2;
 * we request NV12 from the reader so this one path covers it. */
static void nv12_to_bgra(const uint8_t *Y, const uint8_t *UV,
                         int w, int h, int stride, uint8_t *dst) {
	for (int y = 0; y < h; y++) {
		const uint8_t *yr = Y + (size_t)y * stride;
		const uint8_t *uv = UV + (size_t)(y / 2) * stride;
		uint8_t *d = dst + (size_t)y * w * 4;
		for (int x = 0; x < w; x++) {
			int c = yr[x] - 16;
			int u = uv[(x & ~1)] - 128, v = uv[(x & ~1) + 1] - 128;
			int r = (298 * c + 409 * v + 128) >> 8;
			int g = (298 * c - 100 * u - 208 * v + 128) >> 8;
			int b = (298 * c + 516 * u + 128) >> 8;
			d[x*4]   = (uint8_t)(b<0?0:b>255?255:b);
			d[x*4+1] = (uint8_t)(g<0?0:g>255?255:g);
			d[x*4+2] = (uint8_t)(r<0?0:r>255?255:r);
			d[x*4+3] = 0xff;
		}
	}
}

static IMFSourceReader *open_camera(int *w, int *h) {
	IMFAttributes *cfg = NULL;
	MFCreateAttributes(&cfg, 1);
	IMFAttributes_SetGUID(cfg, &MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
	    &MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);

	IMFActivate **devs = NULL; UINT32 ndev = 0;
	if (FAILED(MFEnumDeviceSources(cfg, &devs, &ndev)) || ndev == 0) {
		IMFAttributes_Release(cfg);
		CLOG("no camera found");
		return NULL;
	}
	IMFMediaSource *src = NULL;
	IMFActivate_ActivateObject(devs[0], &IID_IMFMediaSource, (void **)&src);
	WCHAR nm[128] = {0}; UINT32 nl = 0;
	IMFActivate_GetString(devs[0], &MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, nm, 128, &nl);
	CLOG("camera: %ls", nm);
	for (UINT32 i = 0; i < ndev; i++) IMFActivate_Release(devs[i]);
	CoTaskMemFree(devs);
	IMFAttributes_Release(cfg);
	if (!src) return NULL;

	IMFSourceReader *rd = NULL;
	if (FAILED(MFCreateSourceReaderFromMediaSource(src, NULL, &rd))) {
		IMFMediaSource_Release(src);
		return NULL;
	}
	IMFMediaSource_Release(src);

	/* request NV12 output (the reader inserts a converter if needed) */
	IMFMediaType *mt = NULL;
	MFCreateMediaType(&mt);
	IMFMediaType_SetGUID(mt, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
	IMFMediaType_SetGUID(mt, &MF_MT_SUBTYPE, &MFVideoFormat_NV12);
	HRESULT hr = IMFSourceReader_SetCurrentMediaType(rd,
	    (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, mt);
	IMFMediaType_Release(mt);
	if (FAILED(hr)) { CLOG("camera NV12 not accepted: 0x%lx", hr);
	                  IMFSourceReader_Release(rd); return NULL; }

	IMFMediaType *cur = NULL;
	UINT32 cw = 640, ch = 480;
	if (SUCCEEDED(IMFSourceReader_GetCurrentMediaType(rd,
	        (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur))) {
		UINT64 sz = 0;
		IMFMediaType_GetUINT64(cur, &MF_MT_FRAME_SIZE, &sz);
		cw = (UINT32)(sz >> 32); ch = (UINT32)sz;
		IMFMediaType_Release(cur);
	}
	*w = (int)cw & ~1; *h = (int)ch & ~1;
	return rd;
}

static DWORD WINAPI cam_main(LPVOID arg) {
	(void)arg;
	int w = 0, h = 0;
	IMFSourceReader *rd = open_camera(&w, &h);
	if (!rd) { C.active = 0; return 0; }

	uint8_t *frame = malloc((size_t)w * h * 4);
	uint8_t *frame_lo = malloc((size_t)(w / 2) * (h / 2) * 4);
	uint8_t *enc = malloc(1024 * 1024);
	vid_enc *hi = vid_enc_new(w, h, CAM_FPS, milna_vbitrate(CAM_KBPS));
	vid_enc *lo = vid_enc_new(w / 2, h / 2, CAM_FPS, milna_vbitrate(CAM_KBPS_LO));
	if (!frame || !frame_lo || !enc || !hi || !lo) { CLOG("cam init failed"); goto out; }
	CLOG("camera up: %dx%d@%d", w, h, CAM_FPS);

	int first = 1;
	while (C.run) {
		DWORD flags = 0; LONGLONG ts = 0; DWORD sidx = 0;
		IMFSample *s = NULL;
		HRESULT hr = IMFSourceReader_ReadSample(rd,
		    (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &sidx, &flags, &ts, &s);
		if (FAILED(hr)) break;
		if (!s) { if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break; continue; }

		IMFMediaBuffer *buf = NULL;
		if (SUCCEEDED(IMFSample_ConvertToContiguousBuffer(s, &buf))) {
			BYTE *p; DWORD max, len;
			if (SUCCEEDED(IMFMediaBuffer_Lock(buf, &p, &max, &len))) {
				nv12_to_bgra(p, p + (size_t)w * h, w, h, w, frame);
				IMFMediaBuffer_Unlock(buf);

				ui_local_video(frame, w, h, 0);   /* own tile preview */

				int key = 0;
				int force = first || net_keyframe_wanted();
				first = 0;
				int n = vid_enc_frame(hi, frame, force, enc, 1024*1024, &key);
				if (n > 0) net_send_video(enc, n, key, 0, 1);

				int lw = w / 2, lh = h / 2;
				for (int y = 0; y < lh; y++) {
					const uint8_t *r0 = frame + (size_t)(y*2)*w*4;
					const uint8_t *r1 = r0 + (size_t)w*4;
					uint8_t *d = frame_lo + (size_t)y*lw*4;
					for (int x = 0; x < lw; x++) {
						const uint8_t *a=r0+x*8,*b=a+4,*c2=r1+x*8,*e2=c2+4;
						for (int k=0;k<4;k++)
							d[x*4+k]=(uint8_t)((a[k]+b[k]+c2[k]+e2[k])>>2);
					}
				}
				n = vid_enc_frame(lo, frame_lo, force, enc, 1024*1024, &key);
				if (n > 0) net_send_video(enc, n, key, 0, 0);
			}
			IMFMediaBuffer_Release(buf);
		}
		IMFSample_Release(s);
	}
out:
	if (hi) vid_enc_del(hi);
	if (lo) vid_enc_del(lo);
	free(frame); free(frame_lo); free(enc);
	if (rd) IMFSourceReader_Release(rd);
	C.active = 0;
	CLOG("camera stopped");
	return 0;
}

int cam_start(void) {
	if (C.active) return 0;
	C.run = 1; C.active = 1;
	C.th = CreateThread(NULL, 0, cam_main, NULL, 0, NULL);
	if (!C.th) { C.run = C.active = 0; return -1; }
	return 0;
}

void cam_stop(void) {
	if (!C.active) return;
	C.run = 0;
	if (C.th) { WaitForSingleObject(C.th, 2000); CloseHandle(C.th); C.th = NULL; }
	C.active = 0;
}

int cam_active(void) { return C.active; }
