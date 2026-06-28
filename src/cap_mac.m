#import <Foundation/Foundation.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <CoreMedia/CoreMedia.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cap.h"
#include "vid.h"
#include "net.h"
#include "milna.h"
#include "audio.h"

#define CLOG(...) do { fprintf(stderr, "[milna cap] " __VA_ARGS__); fputc('\n', stderr); } while (0)

#define CAP_FPS  12
#define CAP_KBPS    1200
#define CAP_KBPS_LO 300
#define CAP_MAXW 1280   /* scale capture down to at most this (gpu-side) */

@interface MilnaCap : NSObject <SCStreamOutput, SCStreamDelegate>
@end

static struct {
	SCStream *stream;
	MilnaCap *sink;
	dispatch_queue_t q;
	dispatch_queue_t aq;   /* separate queue for audio output */
	vid_enc *venc;           /* high layer: capture res */
	vid_enc *venc_lo;        /* low layer: half res (simulcast) */
	uint8_t *frame;          /* tight bgra staging */
	uint8_t *frame_lo;       /* half-res staging */
	uint8_t *enc;            /* encoded output staging */
	int w, h;
	int enc_up;
	int first;
	volatile int active;
	int16_t aud[480 * 2];   /* interleaved stereo accumulator (CAP_AFRAME) */
	int aud_n;
	int audio_on;
} C;
#define CAP_AFRAME 480 

@implementation MilnaCap
- (void)stream:(SCStream *)stream
    didOutputSampleBuffer:(CMSampleBufferRef)sb
    ofType:(SCStreamOutputType)type {
	(void)stream;
	if (type == SCStreamOutputTypeAudio) {
		if (!C.active || !CMSampleBufferIsValid(sb)) return;
		struct { AudioBufferList l; AudioBuffer extra; } ablx;
		AudioBufferList *ablp = &ablx.l;
		CMBlockBufferRef block = NULL;
		OSStatus s = CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(
		    sb, NULL, ablp, sizeof(ablx), NULL, NULL,
		    kCMSampleBufferFlag_AudioBufferList_Assure16ByteAlignment, &block);
		if (s != noErr || !block) {
			static int e1; if (!e1++) CLOG("audio buf extract failed: %d", (int)s);
			return;
		}
		AudioBufferList abl = *ablp;
		int nframes = (int)CMSampleBufferGetNumSamples(sb);
		const float *f = (const float *)abl.mBuffers[0].mData;
		int nch = (int)abl.mBuffers[0].mNumberChannels;
		static int dbg;
		if (!dbg++) CLOG("AUDIO ARRIVING: %d buffers, ch=%d, frames=%d "
		                 "(buf0 bytes=%u)", (int)ablp->mNumberBuffers, nch,
		                 nframes, (unsigned)abl.mBuffers[0].mDataByteSize);
		if (f && nframes > 0) {
			for (int i = 0; i < nframes; i++) {
				float l, r;
				if (ablp->mNumberBuffers >= 2) {         /* planar stereo */
					l = ((const float *)ablp->mBuffers[0].mData)[i];
					r = ((const float *)ablp->mBuffers[1].mData)[i];
				} else {                                  /* interleaved */
					l = f[i * nch];
					r = nch > 1 ? f[i * nch + 1] : l;
				}
				int16_t L = (int16_t)(l > 1 ? 32767 : l < -1 ? -32768 : l * 32767);
				int16_t R = (int16_t)(r > 1 ? 32767 : r < -1 ? -32768 : r * 32767);
				C.aud[C.aud_n * 2]     = L;
				C.aud[C.aud_n * 2 + 1] = R;
				if (++C.aud_n == CAP_AFRAME) {
					audio_share_feed(C.aud, CAP_AFRAME);
					C.aud_n = 0;
				}
			}
		}
		CFRelease(block);
		return;
	}
	if (type != SCStreamOutputTypeScreen || !C.active) return;
	if (!CMSampleBufferIsValid(sb)) return;
	CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(sb);
	if (!pb) return;   /* status-only buffers (idle screen) have no image */

	int w = (int)CVPixelBufferGetWidth(pb) & ~1;
	int h = (int)CVPixelBufferGetHeight(pb) & ~1;
	if (w < 16 || h < 16) return;

	if (!C.enc_up) {
		C.venc = vid_enc_new(w, h, CAP_FPS, milna_vbitrate(CAP_KBPS));
		C.venc_lo = vid_enc_new(w / 2, h / 2, CAP_FPS, milna_vbitrate(CAP_KBPS_LO));
		if (!C.venc || !C.venc_lo) {
			CLOG("encoder init failed"); C.active = 0; return;
		}
		C.w = w; C.h = h; C.enc_up = 1; C.first = 1;
		C.frame = malloc((size_t)w * h * 4);
		C.frame_lo = malloc((size_t)(w / 2) * (h / 2) * 4);
		C.enc = malloc(2 * 1024 * 1024);
		if (!C.frame || !C.enc) { C.active = 0; return; }
		CLOG("sharing %dx%d@%d", w, h, CAP_FPS);
	}
	if (w != C.w || h != C.h) return;   /* ignore size changes mid-stream */

	CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
	const uint8_t *s = CVPixelBufferGetBaseAddress(pb);
	size_t stride = CVPixelBufferGetBytesPerRow(pb);
	for (int y = 0; y < C.h; y++)
		memcpy(C.frame + (size_t)y * C.w * 4, s + y * stride, (size_t)C.w * 4);
	CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);

	ui_local_video(C.frame, C.w, C.h, 1);   /* sharer sees own share */

	int key = 0;
	int force = C.first || net_keyframe_wanted();
	C.first = 0;
	/* high layer */
	int n = vid_enc_frame(C.venc, C.frame, force, C.enc, 2 * 1024 * 1024, &key);
	if (n > 0) net_send_video(C.enc, n, key, 1, 1);
	/* low layer: 2x2 box downsample, then encode */
	if (C.frame_lo) {
		int lw = C.w / 2, lh = C.h / 2;
		for (int y = 0; y < lh; y++) {
			const uint8_t *r0 = C.frame + (size_t)(y * 2) * C.w * 4;
			const uint8_t *r1 = r0 + (size_t)C.w * 4;
			uint8_t *d = C.frame_lo + (size_t)y * lw * 4;
			for (int x = 0; x < lw; x++) {
				const uint8_t *a = r0 + x * 8, *b = a + 4;
				const uint8_t *c2 = r1 + x * 8, *e = c2 + 4;
				for (int k = 0; k < 4; k++)
					d[x * 4 + k] =
					    (uint8_t)((a[k] + b[k] + c2[k] + e[k]) >> 2);
			}
		}
		n = vid_enc_frame(C.venc_lo, C.frame_lo, force, C.enc,
		                  2 * 1024 * 1024, &key);
		if (n > 0) net_send_video(C.enc, n, key, 1, 0);
	}
}
- (void)stream:(SCStream *)stream didStopWithError:(NSError *)error {
	if (stream != C.stream) return;   

	CLOG("capture stopped: %s",
	     error ? error.localizedDescription.UTF8String : "ok");
	C.active = 0;
	[C.stream release];
	C.stream = nil;
}
@end

int cap_start(void) {
	if (C.active) return 0;
	if (C.stream) cap_stop();
	C.active = 1;
	if (!C.q) C.q = dispatch_queue_create("milna.cap", DISPATCH_QUEUE_SERIAL);
	if (!C.aq) C.aq = dispatch_queue_create("milna.cap.aud", DISPATCH_QUEUE_SERIAL);
	if (!C.sink) C.sink = [MilnaCap new];

	[SCShareableContent getShareableContentWithCompletionHandler:
	 ^(SCShareableContent *content, NSError *err) {
		if (err || !content.displays.count) {
			CLOG("no shareable content (screen recording permission?): %s",
			     err ? err.localizedDescription.UTF8String : "no displays");
			C.active = 0;
			return;
		}
		SCDisplay *disp = content.displays.firstObject;

		SCContentFilter *filter =
		    [[SCContentFilter alloc] initWithDisplay:disp
		                            excludingWindows:@[]];

		int dw = (int)disp.width, dh = (int)disp.height;
		if (dw > CAP_MAXW) { dh = dh * CAP_MAXW / dw; dw = CAP_MAXW; }
		dw &= ~1; dh &= ~1;

		SCStreamConfiguration *cfg = [SCStreamConfiguration new];
		cfg.width = dw;
		cfg.height = dh;
		cfg.pixelFormat = kCVPixelFormatType_32BGRA;
		cfg.minimumFrameInterval = CMTimeMake(1, CAP_FPS);
		cfg.queueDepth = 4;
		cfg.showsCursor = YES;
		cfg.capturesAudio = YES;
		cfg.sampleRate = 48000;
		cfg.channelCount = 2;

		SCStream *st = [[SCStream alloc] initWithFilter:filter
		                                  configuration:cfg
		                                       delegate:C.sink];
		[filter release];
		[cfg release];
		NSError *aerr = nil;
		[st addStreamOutput:C.sink
		               type:SCStreamOutputTypeScreen
		 sampleHandlerQueue:C.q
		              error:&aerr];
		if (aerr) { CLOG("addStreamOutput: %s", aerr.localizedDescription.UTF8String);
		            C.active = 0; return; }
		@try {
			NSError *auerr = nil;
			[st addStreamOutput:C.sink
			               type:SCStreamOutputTypeAudio
			 sampleHandlerQueue:C.aq
			              error:&auerr];
			if (auerr) {
				CLOG("audio output (non-fatal): %s",
				     auerr.localizedDescription.UTF8String);
			} else {
				audio_share_start(); C.audio_on = 1;
			}
		} @catch (NSException *ex) {
			CLOG("audio output exception (non-fatal): %s",
			     ex.reason.UTF8String);
		}
		[st startCaptureWithCompletionHandler:^(NSError *serr) {
			if (serr) {
				CLOG("startCapture: %s", serr.localizedDescription.UTF8String);
				C.active = 0;
			}
		}];
		C.stream = st;
	}];
	return 0;
}

void cap_stop(void) {
	if (!C.active && !C.stream) return;
	C.active = 0;
	if (C.audio_on) { audio_share_stop(); C.audio_on = 0; C.aud_n = 0; }
	SCStream *st = C.stream; C.stream = nil;
	if (st) {
		dispatch_semaphore_t sem = dispatch_semaphore_create(0);
		[st stopCaptureWithCompletionHandler:^(NSError *e) {
			(void)e;
			dispatch_semaphore_signal(sem);
		}];
		dispatch_semaphore_wait(sem,
		    dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
		[st release];
	}
	if (C.q) dispatch_sync(C.q, ^{});
	if (C.enc_up) {
		vid_enc_del(C.venc); C.venc = NULL;
		vid_enc_del(C.venc_lo); C.venc_lo = NULL;
		C.enc_up = 0;
	}
	free(C.frame); C.frame = NULL;
	free(C.frame_lo); C.frame_lo = NULL;
	free(C.enc); C.enc = NULL;
	CLOG("share stopped");
}

int cap_active(void) { return C.active; }
