#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include "cap.h"
#include "vid.h"
#include "net.h"
#include "milna.h"
#include "audio.h"

#define CAP_FPS     15
#define CAP_KBPS    1200
#define CAP_KBPS_LO 300
#define CAP_MAXW    1280

#define CLOG(...) do { fprintf(stderr, "[milna cap] " __VA_ARGS__); fputc('\n', stderr); } while (0)

static struct {
	HANDLE th;
	HANDLE ath;            /* WASAPI loopback audio thread */
	volatile int run, active;
} C;

#define CAP_AFRAME 480   /* must equal audio FRAME (10ms @ 48k) */

static DWORD WINAPI cap_audio_main(LPVOID arg) {
	(void)arg;
	CoInitializeEx(NULL, COINIT_MULTITHREADED);
	IMMDeviceEnumerator *en = NULL;
	IMMDevice *dev = NULL;
	IAudioClient *ac = NULL;
	IAudioCaptureClient *cc = NULL;
	WAVEFORMATEX *wf = NULL;

	const CLSID CLSID_MMDeviceEnumerator_ =
	    {0xbcde0395,0xe52f,0x467c,{0x8e,0x3d,0xc4,0x57,0x92,0x91,0x69,0x2e}};
	const IID IID_IMMDeviceEnumerator_ =
	    {0xa95664d2,0x9614,0x4f35,{0xa7,0x46,0xde,0x8d,0xb6,0x36,0x17,0xe6}};
	const IID IID_IAudioClient_ =
	    {0x1cb9ad4c,0xdbfa,0x4c32,{0xb1,0x78,0xc2,0xf5,0x68,0xa7,0x03,0xb2}};
	const IID IID_IAudioCaptureClient_ =
	    {0xc8adbd64,0xe71e,0x48a0,{0xa4,0xde,0x18,0x5c,0x39,0x5c,0xd3,0x17}};

	if (CoCreateInstance(&CLSID_MMDeviceEnumerator_, NULL, CLSCTX_ALL,
	        &IID_IMMDeviceEnumerator_, (void **)&en) != S_OK) goto done;
	/* eRender + eConsole = the default speakers; loopback captures its mix */
	if (en->lpVtbl->GetDefaultAudioEndpoint(en, eRender, eConsole, &dev) != S_OK)
		goto done;
	if (dev->lpVtbl->Activate(dev, &IID_IAudioClient_, CLSCTX_ALL, NULL,
	        (void **)&ac) != S_OK) goto done;
	if (ac->lpVtbl->GetMixFormat(ac, &wf) != S_OK) goto done;
	/* loopback mode: AUDCLNT_STREAMFLAGS_LOOPBACK */
	if (ac->lpVtbl->Initialize(ac, AUDCLNT_SHAREMODE_SHARED,
	        0x00020000 /* LOOPBACK */, 10000000, 0, wf, NULL) != S_OK) goto done;
	if (ac->lpVtbl->GetService(ac, &IID_IAudioCaptureClient_,
	        (void **)&cc) != S_OK) goto done;
	if (ac->lpVtbl->Start(ac) != S_OK) goto done;

	int srcrate = wf->nSamplesPerSec;
	int srcch   = wf->nChannels;
	int isfloat = (wf->wFormatTag == 3 /* IEEE_FLOAT */) ||
	    (wf->wFormatTag == 0xFFFE /* EXTENSIBLE */ && wf->wBitsPerSample == 32);
	CLOG("loopback: %d Hz, %d ch, %s", srcrate, srcch,
	     isfloat ? "float" : "int16");

	static int16_t acc[CAP_AFRAME];
	int accn = 0;
	double phase = 0.0, step = (double)srcrate / 48000.0;
	int16_t prev = 0;

	while (C.run) {
		UINT32 avail = 0;
		if (cc->lpVtbl->GetNextPacketSize(cc, &avail) != S_OK) break;
		if (avail == 0) { Sleep(5); continue; }
		BYTE *data; UINT32 frames; DWORD flags;
		if (cc->lpVtbl->GetBuffer(cc, &data, &frames, &flags, NULL, NULL) != S_OK)
			break;
		for (UINT32 i = 0; i < frames; i++) {
			/* downmix this source frame to one mono int16 sample */
			int32_t m = 0;
			if (flags & 2 /* SILENT */) {
				m = 0;
			} else if (isfloat) {
				const float *fp = (const float *)data + (size_t)i * srcch;
				float s = 0; for (int c = 0; c < srcch; c++) s += fp[c];
				s /= srcch;
				m = (int32_t)(s > 1 ? 32767 : s < -1 ? -32768 : s * 32767);
			} else {
				const int16_t *sp = (const int16_t *)data + (size_t)i * srcch;
				int32_t s = 0; for (int c = 0; c < srcch; c++) s += sp[c];
				m = s / srcch;
			}
			/* resample srcrate->48k by simple linear interpolation */
			int16_t cur = (int16_t)m;
			phase += 1.0;
			while (phase >= step) {
				phase -= step;
				int16_t out = (int16_t)(((int)prev + cur) / 2);
				acc[accn++] = out;
				if (accn == CAP_AFRAME) {
					audio_share_feed(acc, CAP_AFRAME);
					accn = 0;
				}
			}
			prev = cur;
		}
		cc->lpVtbl->ReleaseBuffer(cc, frames);
	}
	ac->lpVtbl->Stop(ac);

done:
	if (cc) cc->lpVtbl->Release(cc);
	if (wf) CoTaskMemFree(wf);
	if (ac) ac->lpVtbl->Release(ac);
	if (dev) dev->lpVtbl->Release(dev);
	if (en) en->lpVtbl->Release(en);
	CoUninitialize();
	return 0;
}

static DWORD WINAPI cap_main(LPVOID arg) {
	(void)arg;
	int sw = GetSystemMetrics(SM_CXSCREEN);
	int sh = GetSystemMetrics(SM_CYSCREEN);
	int dw = sw, dh = sh;
	if (dw > CAP_MAXW) { dh = sh * CAP_MAXW / sw; dw = CAP_MAXW; }
	dw &= ~3; dh &= ~3;

	HDC sdc = GetDC(NULL);
	HDC mdc = CreateCompatibleDC(sdc);
	BITMAPINFO bi = {0};
	bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
	bi.bmiHeader.biWidth = sw;
	bi.bmiHeader.biHeight = -sh;            /* top-down */
	bi.bmiHeader.biPlanes = 1;
	bi.bmiHeader.biBitCount = 32;
	bi.bmiHeader.biCompression = BI_RGB;
	void *shot = NULL;
	HBITMAP bmp = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, &shot, NULL, 0);
	HGDIOBJ old = SelectObject(mdc, bmp);

	uint8_t *frame = malloc((size_t)dw * dh * 4);
	uint8_t *frame_lo = malloc((size_t)(dw / 2) * (dh / 2) * 4);
	uint8_t *enc = malloc(2 * 1024 * 1024);
	vid_enc *hi = vid_enc_new(dw, dh, CAP_FPS, milna_vbitrate(CAP_KBPS));
	vid_enc *lo = vid_enc_new(dw / 2, dh / 2, CAP_FPS, milna_vbitrate(CAP_KBPS_LO));
	if (!frame || !frame_lo || !enc || !hi || !lo || !shot) {
		CLOG("capture init failed");
		goto out;
	}
	CLOG("sharing %dx%d@%d (gdi)", dw, dh, CAP_FPS);

	int first = 1;
	while (C.run) {
		DWORD t0 = GetTickCount();

		BitBlt(mdc, 0, 0, sw, sh, sdc, 0, 0, SRCCOPY | CAPTUREBLT);
		CURSORINFO ci = { sizeof(ci) };
		if (GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING))
			DrawIconEx(mdc, ci.ptScreenPos.x, ci.ptScreenPos.y,
			           ci.hCursor, 0, 0, 0, NULL, DI_NORMAL);

		/* nearest-neighbour scale screen -> frame */
		const uint32_t *sp = shot;
		for (int y = 0; y < dh; y++) {
			const uint32_t *srow = sp + (size_t)(y * sh / dh) * sw;
			uint32_t *drow = (uint32_t *)frame + (size_t)y * dw;
			for (int x = 0; x < dw; x++)
				drow[x] = srow[x * sw / dw];
		}

		ui_local_video(frame, dw, dh, 1);   /* sharer sees own share */

		int key = 0;
		int force = first || net_keyframe_wanted();
		first = 0;
		int n = vid_enc_frame(hi, frame, force, enc, 2 * 1024 * 1024, &key);
		if (n > 0) net_send_video(enc, n, key, 1, 1);

		for (int y = 0; y < dh / 2; y++) {       /* 2x2 box downsample */
			const uint8_t *r0 = frame + (size_t)(y * 2) * dw * 4;
			const uint8_t *r1 = r0 + (size_t)dw * 4;
			uint8_t *d = frame_lo + (size_t)y * (dw / 2) * 4;
			for (int x = 0; x < dw / 2; x++) {
				const uint8_t *a = r0 + x * 8, *b = a + 4;
				const uint8_t *c2 = r1 + x * 8, *e2 = c2 + 4;
				for (int k = 0; k < 4; k++)
					d[x * 4 + k] =
					    (uint8_t)((a[k] + b[k] + c2[k] + e2[k]) >> 2);
			}
		}
		n = vid_enc_frame(lo, frame_lo, force, enc, 2 * 1024 * 1024, &key);
		if (n > 0) net_send_video(enc, n, key, 1, 0);

		DWORD spent = GetTickCount() - t0;
		DWORD frame_ms = 1000 / CAP_FPS;
		if (spent < frame_ms) Sleep(frame_ms - spent);
	}

out:
	vid_enc_del(hi); vid_enc_del(lo);
	free(frame); free(frame_lo); free(enc);
	SelectObject(mdc, old);
	if (bmp) DeleteObject(bmp);
	DeleteDC(mdc);
	ReleaseDC(NULL, sdc);
	C.active = 0;
	CLOG("share stopped");
	return 0;
}

int cap_start(void) {
	if (C.active) return 0;
	C.run = 1;
	C.active = 1;
	C.th = CreateThread(NULL, 0, cap_main, NULL, 0, NULL);
	if (!C.th) { C.run = C.active = 0; return -1; }
	audio_share_start();
	C.ath = CreateThread(NULL, 0, cap_audio_main, NULL, 0, NULL);
	if (!C.ath) CLOG("loopback audio thread failed (screen still shares)");
	return 0;
}

void cap_stop(void) {
	if (!C.active) return;
	C.run = 0;
	if (C.th) {
		WaitForSingleObject(C.th, 2000);
		CloseHandle(C.th);
		C.th = NULL;
	}
	if (C.ath) {
		WaitForSingleObject(C.ath, 2000);
		CloseHandle(C.ath);
		C.ath = NULL;
	}
	audio_share_stop();
	C.active = 0;
}

int cap_active(void) { return C.active; }
