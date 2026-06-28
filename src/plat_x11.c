#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <stdlib.h>
#include <string.h>
#include "milna.h"
#include "microui.h"

static int mu_key(KeySym k) {
	switch (k) {
		case XK_Shift_L: case XK_Shift_R: return MU_KEY_SHIFT;
		case XK_Control_L: case XK_Control_R: return MU_KEY_CTRL;
		case XK_Return: case XK_KP_Enter: return MU_KEY_RETURN;
		case XK_BackSpace: return MU_KEY_BACKSPACE;
		default: return 0;
	}
}

static Window g_win;
void plat_invalidate(void) {
	if (!g_win) return;
	Display *d = XOpenDisplay(NULL);
	if (!d) return;
	XEvent e = {0};
	e.type = Expose;
	e.xexpose.window = g_win;
	XSendEvent(d, g_win, False, ExposureMask, &e);
	XFlush(d);
	XCloseDisplay(d);
}

int main(void) {
	Display *dpy = XOpenDisplay(NULL);
	if (!dpy) return 1;
	int scr = DefaultScreen(dpy);
	int w = 400, h = 280;
	Window win; g_win = win = XCreateSimpleWindow(dpy, RootWindow(dpy, scr), 0, 0, w, h, 0,
	                                 BlackPixel(dpy, scr), BlackPixel(dpy, scr));
	XStoreName(dpy, win, "milna");
	XSelectInput(dpy, win, ExposureMask | KeyPressMask | KeyReleaseMask |
	             ButtonPressMask | ButtonReleaseMask | PointerMotionMask |
	             StructureNotifyMask);
	Atom wm_del = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
	XSetWMProtocols(dpy, win, &wm_del, 1);
	XMapWindow(dpy, win);

	Visual *vis = DefaultVisual(dpy, scr);
	GC gc = DefaultGC(dpy, scr);

	fb f = { .w = w, .h = h };
	f.px = malloc((size_t)w * h * 4);
	XImage *img = XCreateImage(dpy, vis, DefaultDepth(dpy, scr), ZPixmap, 0,
	                           (char *)f.px, w, h, 32, 0);

	ui_init();

	for (;;) {
		XEvent ev;
		XNextEvent(dpy, &ev);
		in_event ie = {0};
		int quit = 0, resized = 0;

		switch (ev.type) {
		case Expose: ie.kind = M_NONE; break;
		case ConfigureNotify:
			if (ev.xconfigure.width != f.w || ev.xconfigure.height != f.h) {
				f.w = ev.xconfigure.width; f.h = ev.xconfigure.height;
				img->data = NULL; XDestroyImage(img);
				f.px = malloc((size_t)f.w * f.h * 4);
				img = XCreateImage(dpy, vis, DefaultDepth(dpy, scr), ZPixmap, 0,
				                   (char *)f.px, f.w, f.h, 32, 0);
				resized = 1;
			}
			break;
		case MotionNotify: ie.kind = M_MOVE; ie.x = ev.xmotion.x; ie.y = ev.xmotion.y; break;
		case ButtonPress: case ButtonRelease:
			ie.kind = (ev.type == ButtonPress) ? M_DOWN : M_UP;
			ie.x = ev.xbutton.x; ie.y = ev.xbutton.y;
			ie.btn = (ev.xbutton.button == Button1) ? MU_MOUSE_LEFT :
			         (ev.xbutton.button == Button3) ? MU_MOUSE_RIGHT : MU_MOUSE_MIDDLE;
			break;
		case KeyPress: case KeyRelease: {
			KeySym ks; char buf[8] = {0};
			int n = XLookupString(&ev.xkey, buf, sizeof(buf) - 1, &ks, NULL);
			int mk = mu_key(ks);
			if (ev.type == KeyPress) {
				if (mk) { ie.kind = M_KEY_DOWN; ie.key = mk; }
				else if (n > 0 && (unsigned char)buf[0] >= 32) {
					ie.kind = M_TEXT; memcpy(ie.text, buf, n);
				}
			} else if (mk) { ie.kind = M_KEY_UP; ie.key = mk; }
			break;
		}
		case ClientMessage:
			if ((Atom)ev.xclient.data.l[0] == wm_del) quit = 1;
			break;
		}
		if (quit) break;
		if (ie.kind != M_NONE) ui_input(&ie);

		if (ie.kind != M_NONE || resized || ev.type == Expose || ui_needs_redraw()) {
			ui_frame(&f);
			XPutImage(dpy, win, gc, img, 0, 0, 0, 0, f.w, f.h);
		}
	}

	img->data = NULL; XDestroyImage(img); free(f.px);
	XCloseDisplay(dpy);
	return 0;
}
