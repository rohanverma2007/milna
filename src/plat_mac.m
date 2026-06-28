#import <Cocoa/Cocoa.h>
#import <AVFoundation/AVFoundation.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#include <stdlib.h>
#include <string.h>
#include "milna.h"
#include "update.h"
#include <dispatch/dispatch.h>
#include "microui.h"

static fb F;
static CGColorSpaceRef CS;
static NSView *g_view;

void update_dispatch_bg(void) {
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		@autoreleasepool {
			update_run_blocking();
		}
		dispatch_async(dispatch_get_main_queue(), ^{
			if (g_view) [g_view setNeedsDisplay:YES];
		});
	});
}

void plat_invalidate(void) {
	NSView *v = g_view;
	if (!v) return;
	dispatch_async(dispatch_get_main_queue(), ^{
		[v setNeedsDisplay:YES];
	});
}

static int mu_key(unsigned short kc) {
	switch (kc) {
		case 56: case 60: return MU_KEY_SHIFT;
		case 59: case 62: return MU_KEY_CTRL;
		case 36: case 76: return MU_KEY_RETURN;
		case 51: return MU_KEY_BACKSPACE;
		default: return 0;
	}
}

@interface MilnaView : NSView
@end

@implementation MilnaView
- (BOOL)isFlipped { return YES; }
- (BOOL)acceptsFirstResponder { return YES; }

- (void)ensureBuf {
	int w = (int)self.bounds.size.width, h = (int)self.bounds.size.height;
	if (w <= 0 || h <= 0) return;
	if (w == F.w && h == F.h && F.px) return;
	free(F.px); F.w = w; F.h = h;
	F.px = malloc((size_t)w * h * 4);
}

- (void)drawRect:(NSRect)dirty {
	(void)dirty;
	[self ensureBuf];
	if (!F.px) return;
	ui_frame(&F);
	CGContextRef ctx = [[NSGraphicsContext currentContext] CGContext];

	static CGDataProviderRef dp;
	static void *dp_ptr; static size_t dp_sz;
	size_t sz = (size_t)F.w * F.h * 4;
	if (dp_ptr != F.px || dp_sz != sz) {
		if (dp) CGDataProviderRelease(dp);
		dp = CGDataProviderCreateWithData(NULL, F.px, sz, NULL);
		dp_ptr = F.px; dp_sz = sz;
	}
	CGImageRef img = CGImageCreate(F.w, F.h, 8, 32, (size_t)F.w * 4, CS,
	    kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little,
	    dp, NULL, false, kCGRenderingIntentDefault);

	CGContextSaveGState(ctx);
	CGContextTranslateCTM(ctx, 0, F.h);
	CGContextScaleCTM(ctx, 1.0, -1.0);
	CGContextDrawImage(ctx, CGRectMake(0, 0, F.w, F.h), img);
	CGContextRestoreGState(ctx);

	CGImageRelease(img);
}

- (void)feed:(in_event)e { ui_input(&e); [self setNeedsDisplay:YES]; }

- (void)feedChar:(unsigned char)c {
	if (c >= 32 && c < 127) {
		in_event e = {.kind=M_TEXT};
		e.text[0] = (char)c; e.text[1] = 0;
		[self feed:e];
	}
}

- (mu_Vec2)pt:(NSEvent *)ev {
	NSPoint p = [self convertPoint:ev.locationInWindow fromView:nil];
	return mu_vec2((int)p.x, (int)p.y);
}
- (void)mouseMoved:(NSEvent *)ev      { mu_Vec2 p=[self pt:ev]; [self feed:(in_event){.kind=M_MOVE,.x=p.x,.y=p.y}]; }
- (void)mouseDragged:(NSEvent *)ev    { [self mouseMoved:ev]; }
- (void)mouseDown:(NSEvent *)ev       { mu_Vec2 p=[self pt:ev]; [self feed:(in_event){.kind=M_DOWN,.x=p.x,.y=p.y,.btn=MU_MOUSE_LEFT}]; }
- (void)mouseUp:(NSEvent *)ev         { mu_Vec2 p=[self pt:ev]; [self feed:(in_event){.kind=M_UP,.x=p.x,.y=p.y,.btn=MU_MOUSE_LEFT}]; }
- (void)rightMouseDown:(NSEvent *)ev  { mu_Vec2 p=[self pt:ev]; [self feed:(in_event){.kind=M_DOWN,.x=p.x,.y=p.y,.btn=MU_MOUSE_RIGHT}]; }
- (void)rightMouseUp:(NSEvent *)ev    { mu_Vec2 p=[self pt:ev]; [self feed:(in_event){.kind=M_UP,.x=p.x,.y=p.y,.btn=MU_MOUSE_RIGHT}]; }

- (void)keyDown:(NSEvent *)ev {
	NSEventModifierFlags mods = ev.modifierFlags;

	/* ---- cmd shortcuts (no menu bar, so handle them here) ---- */
	if (mods & NSEventModifierFlagCommand) {
		NSString *k = ev.charactersIgnoringModifiers.lowercaseString;
		if ([k isEqualToString:@"q"]) { [NSApp terminate:nil]; return; }
		if ([k isEqualToString:@"w"]) { [self.window close]; return; }
		if ([k isEqualToString:@"m"]) { [self.window miniaturize:nil]; return; }
		if ([k isEqualToString:@"v"]) {   
			NSString *pb = [[NSPasteboard generalPasteboard]
			                stringForType:NSPasteboardTypeString];
			if (pb) {
				const char *u = pb.UTF8String;
				int fed = 0;
				for (const char *p = u; *p && fed < 200; p++, fed++)
					[self feedChar:(unsigned char)*p];
			}
			return;
		}
		return;
	}

	int mk = mu_key(ev.keyCode);
	if (mk) { [self feed:(in_event){.kind=M_KEY_DOWN,.key=mk}]; return; }

	const char *s = ev.characters.UTF8String;
	if (s && s[0] && !s[1]) [self feedChar:(unsigned char)s[0]];
}
- (void)keyUp:(NSEvent *)ev {
	if (ev.modifierFlags & NSEventModifierFlagCommand) return;
	int mk = mu_key(ev.keyCode);
	if (mk) [self feed:(in_event){.kind=M_KEY_UP,.key=mk}];
}
@end

@interface App : NSObject <NSApplicationDelegate>
@end
@implementation App
- (void)applicationDidFinishLaunching:(NSNotification *)n {
	(void)n;
	NSRect r = NSMakeRect(0, 0, 400, 280);
	NSWindow *win = [[NSWindow alloc] initWithContentRect:r
	    styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
	               NSWindowStyleMaskResizable | NSWindowStyleMaskMiniaturizable)
	    backing:NSBackingStoreBuffered defer:NO];
	win.title = @"milna";
	win.acceptsMouseMovedEvents = YES;
	MilnaView *v = [[MilnaView alloc] initWithFrame:r];
	g_view = v;
	win.contentView = v;
	[win makeFirstResponder:v];
	[win center];
	[win makeKeyAndOrderFront:nil];
	[NSApp activateIgnoringOtherApps:YES];

	[AVCaptureDevice requestAccessForMediaType:AVMediaTypeAudio
	                         completionHandler:^(BOOL granted) {
		if (!granted) NSLog(@"[milna] microphone permission denied");
	}];

	NSTimer *ut = [NSTimer timerWithTimeInterval:2.0 repeats:YES
	    block:^(NSTimer *t) {
		static int kicked, shown;
		if (!kicked) { update_check_async(); kicked = 1; }
		if (!shown && update_ready()) {   
			shown = 1;
			ui_mark_dirty();              /* force build() to add the banner */
			plat_invalidate();
			[t invalidate];               /* banner is up; stop polling */
		}
	}];
	[[NSRunLoop mainRunLoop] addTimer:ut forMode:NSRunLoopCommonModes];
}
- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)a { (void)a; return YES; }
@end

int main(void) {
	CS = CGColorSpaceCreateDeviceRGB();
	ui_init();
	@autoreleasepool {
		[NSApplication sharedApplication];
		[NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
		App *d = [App new];
		NSApp.delegate = d;
		[NSApp run];   /* event-driven run loop: blocks until events */
	}
	return 0;
}
