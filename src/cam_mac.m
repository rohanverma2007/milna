#import <AVFoundation/AVFoundation.h>
#import <CoreVideo/CoreVideo.h>
#import <CoreMedia/CoreMedia.h>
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

@interface MilnaCamSink : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate>
@end

static struct {
	AVCaptureSession *sess;
	MilnaCamSink *sink;
	dispatch_queue_t q;
	vid_enc *hi, *lo;
	uint8_t *frame, *frame_lo, *enc;
	int w, h;
	int enc_up, first;
	volatile int active;
} C;

@implementation MilnaCamSink
- (void)captureOutput:(AVCaptureOutput *)output
    didOutputSampleBuffer:(CMSampleBufferRef)sb
           fromConnection:(AVCaptureConnection *)conn {
	(void)output; (void)conn;
	if (!C.active) return;
	CVImageBufferRef pb = CMSampleBufferGetImageBuffer(sb);
	if (!pb) return;

	int w = (int)CVPixelBufferGetWidth(pb) & ~3;
	int h = (int)CVPixelBufferGetHeight(pb) & ~3;
	if (w < 16 || h < 16) return;

	if (!C.enc_up) {
		C.hi = vid_enc_new(w, h, CAM_FPS, milna_vbitrate(CAM_KBPS));
		C.lo = vid_enc_new(w / 2, h / 2, CAM_FPS, milna_vbitrate(CAM_KBPS_LO));
		C.frame = malloc((size_t)w * h * 4);
		C.frame_lo = malloc((size_t)(w / 2) * (h / 2) * 4);
		C.enc = malloc(1024 * 1024);
		if (!C.hi || !C.lo || !C.frame || !C.frame_lo || !C.enc) {
			CLOG("camera encoder init failed");
			C.active = 0;
			return;
		}
		C.w = w; C.h = h; C.enc_up = 1; C.first = 1;
		CLOG("camera up: %dx%d@%d", w, h, CAM_FPS);
	}
	if (w != C.w || h != C.h) return;   /* mode changed mid-flight: skip */

	CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
	const uint8_t *src = CVPixelBufferGetBaseAddress(pb);
	size_t stride = CVPixelBufferGetBytesPerRow(pb);
	for (int y = 0; y < C.h; y++)
		memcpy(C.frame + (size_t)y * C.w * 4, src + y * stride,
		       (size_t)C.w * 4);
	CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);

	ui_local_video(C.frame, C.w, C.h, 0);   /* own tile shows own camera */

	int key = 0;
	int force = C.first || net_keyframe_wanted();
	C.first = 0;
	int n = vid_enc_frame(C.hi, C.frame, force, C.enc, 1024 * 1024, &key);
	if (n > 0) net_send_video(C.enc, n, key, 0, 1);   /* camera, high */

	int lw = C.w / 2, lh = C.h / 2;
	for (int y = 0; y < lh; y++) {
		const uint8_t *r0 = C.frame + (size_t)(y * 2) * C.w * 4;
		const uint8_t *r1 = r0 + (size_t)C.w * 4;
		uint8_t *d = C.frame_lo + (size_t)y * lw * 4;
		for (int x = 0; x < lw; x++) {
			const uint8_t *a = r0 + x * 8, *b = a + 4;
			const uint8_t *c2 = r1 + x * 8, *e = c2 + 4;
			for (int k = 0; k < 4; k++)
				d[x * 4 + k] = (uint8_t)((a[k] + b[k] + c2[k] + e[k]) >> 2);
		}
	}
	n = vid_enc_frame(C.lo, C.frame_lo, force, C.enc, 1024 * 1024, &key);
	if (n > 0) net_send_video(C.enc, n, key, 0, 0);   /* camera, low */
}
@end

static void cam_session_start(void) {
	AVCaptureDevice *dev =
	    [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeVideo];
	if (!dev) { CLOG("no camera found"); C.active = 0; return; }

	NSError *err = nil;
	AVCaptureDeviceInput *in =
	    [AVCaptureDeviceInput deviceInputWithDevice:dev error:&err];
	if (!in) {
		CLOG("camera input: %s",
		     err ? err.localizedDescription.UTF8String : "failed");
		C.active = 0;
		return;
	}

	AVCaptureSession *s = [[AVCaptureSession alloc] init];
	if ([s canSetSessionPreset:AVCaptureSessionPreset640x480])
		s.sessionPreset = AVCaptureSessionPreset640x480;
	[s addInput:in];

	AVCaptureVideoDataOutput *out = [[AVCaptureVideoDataOutput alloc] init];
	out.videoSettings = @{
		(id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_32BGRA)
	};
	out.alwaysDiscardsLateVideoFrames = YES;
	[out setSampleBufferDelegate:C.sink queue:C.q];
	[s addOutput:out];
	[out release];

	if ([dev lockForConfiguration:NULL]) {   /* cap to CAM_FPS if allowed */
		@try {
			dev.activeVideoMinFrameDuration = CMTimeMake(1, CAM_FPS);
			dev.activeVideoMaxFrameDuration = CMTimeMake(1, CAM_FPS);
		} @catch (NSException *e) { (void)e; }
		[dev unlockForConfiguration];
	}

	[s startRunning];
	C.sess = s;
}

int cam_start(void) {
	if (C.active) return 0;
	if (!C.q) C.q = dispatch_queue_create("milna.cam", NULL);
	if (!C.sink) C.sink = [MilnaCamSink new];
	C.active = 1;
	[AVCaptureDevice requestAccessForMediaType:AVMediaTypeVideo
	                         completionHandler:^(BOOL ok) {
		if (!ok) {
			CLOG("camera permission denied");
			C.active = 0;
			return;
		}
		dispatch_async(C.q, ^{ cam_session_start(); });
	}];
	return 0;
}

void cam_stop(void) {
	if (!C.active && !C.sess) return;
	C.active = 0;
	AVCaptureSession *s = C.sess; C.sess = nil;
	if (s) {
		[s stopRunning];
		[s release];
	}
	if (C.q) dispatch_sync(C.q, ^{});   /* drain in-flight frame handlers */
	if (C.enc_up) {
		vid_enc_del(C.hi); C.hi = NULL;
		vid_enc_del(C.lo); C.lo = NULL;
		C.enc_up = 0;
	}
	free(C.frame); C.frame = NULL;
	free(C.frame_lo); C.frame_lo = NULL;
	free(C.enc); C.enc = NULL;
	CLOG("camera stopped");
}

int cam_active(void) { return C.active; }
