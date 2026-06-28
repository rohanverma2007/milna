#include <windows.h>
#include <stdlib.h>
#include <string.h>
#include "milna.h"
#include "update.h"
#include "microui.h"

static fb F;
static BITMAPINFO BI;

static int mu_key(WPARAM vk) {
	switch (vk) {
		case VK_SHIFT:   return MU_KEY_SHIFT;
		case VK_CONTROL: return MU_KEY_CTRL;
		case VK_RETURN:  return MU_KEY_RETURN;
		case VK_BACK:    return MU_KEY_BACKSPACE;
		default: return 0;
	}
}

static void ensure_buf(int w, int h) {
	if (w == F.w && h == F.h && F.px) return;
	free(F.px);
	F.w = w; F.h = h;
	F.px = malloc((size_t)w * h * 4);
	BI = (BITMAPINFO){0};
	BI.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
	BI.bmiHeader.biWidth = w;
	BI.bmiHeader.biHeight = -h;        /* negative = top-down, no flip needed */
	BI.bmiHeader.biPlanes = 1;
	BI.bmiHeader.biBitCount = 32;
	BI.bmiHeader.biCompression = BI_RGB;
}

static void redraw(HWND hwnd) { InvalidateRect(hwnd, NULL, FALSE); }

static HWND g_hwnd;
void plat_invalidate(void) { if (g_hwnd) InvalidateRect(g_hwnd, NULL, FALSE); }

static LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
	in_event e = {0};
	switch (msg) {
	case WM_SIZE:
		ensure_buf(LOWORD(lp), HIWORD(lp));
		redraw(hwnd);
		return 0;
	case WM_MOUSEMOVE:
		e.kind = M_MOVE; e.x = (short)LOWORD(lp); e.y = (short)HIWORD(lp);
		ui_input(&e); redraw(hwnd); return 0;
	case WM_LBUTTONDOWN: case WM_LBUTTONUP:
		e.kind = (msg == WM_LBUTTONDOWN) ? M_DOWN : M_UP;
		e.x = (short)LOWORD(lp); e.y = (short)HIWORD(lp); e.btn = MU_MOUSE_LEFT;
		ui_input(&e); redraw(hwnd); return 0;
	case WM_RBUTTONDOWN: case WM_RBUTTONUP:
		e.kind = (msg == WM_RBUTTONDOWN) ? M_DOWN : M_UP;
		e.x = (short)LOWORD(lp); e.y = (short)HIWORD(lp); e.btn = MU_MOUSE_RIGHT;
		ui_input(&e); redraw(hwnd); return 0;
	case WM_TIMER:
		if (wp == 1) {
			static int kicked, shown;
			if (!kicked) { update_check_async(); kicked = 1; }
			if (!shown && update_ready()) {
				shown = 1; ui_mark_dirty(); redraw(hwnd);
				KillTimer(hwnd, 1);
			}
		}
		return 0;
	case WM_KEYDOWN: case WM_KEYUP: {
		if (msg == WM_KEYDOWN && wp == 'V' && (GetKeyState(VK_CONTROL) & 0x8000)) {
			if (OpenClipboard(hwnd)) {       /* paste, capped per frame */
				HANDLE h = GetClipboardData(CF_TEXT);
				char *t = h ? GlobalLock(h) : NULL;
				if (t) {
					int fed = 0;
					for (const char *q = t; *q && fed < 200; q++, fed++)
						if (*q >= 32 && *q < 127) {
							in_event pe = {0};
							pe.kind = M_TEXT; pe.text[0] = *q;
							ui_input(&pe);
						}
					GlobalUnlock(h);
				}
				CloseClipboard();
				redraw(hwnd);
			}
			return 0;
		}
		int mk = mu_key(wp);
		if (mk) { e.kind = (msg == WM_KEYDOWN) ? M_KEY_DOWN : M_KEY_UP; e.key = mk;
		          ui_input(&e); redraw(hwnd); }
		return 0;
	}
	case WM_CHAR:
		if (wp >= 32 && wp < 127) {
			e.kind = M_TEXT; e.text[0] = (char)wp;
			ui_input(&e); redraw(hwnd);
		}
		return 0;
	case WM_PAINT: {
		PAINTSTRUCT ps; HDC dc = BeginPaint(hwnd, &ps);
		ui_frame(&F);
		StretchDIBits(dc, 0, 0, F.w, F.h, 0, 0, F.w, F.h,
		              F.px, &BI, DIB_RGB_COLORS, SRCCOPY);
		EndPaint(hwnd, &ps);
		return 0;
	}
	case WM_DESTROY: PostQuitMessage(0); return 0;
	}
	return DefWindowProc(hwnd, msg, wp, lp);
}

int main(void) {                 /* console subsystem: logs stay visible */
	HINSTANCE inst = GetModuleHandle(NULL);
	int show = SW_SHOW;
	ui_init();
	WNDCLASS wc = {0};
	wc.lpfnWndProc = wndproc;
	wc.hInstance = inst;
	wc.lpszClassName = "milna";
	wc.hCursor = LoadCursor(NULL, IDC_ARROW);
	RegisterClass(&wc);

	HWND hwnd; g_hwnd = hwnd = CreateWindow("milna", "milna", WS_OVERLAPPEDWINDOW,
	    CW_USEDEFAULT, CW_USEDEFAULT, 640, 560, NULL, NULL, inst, NULL);
	ShowWindow(hwnd, show);
	SetTimer(hwnd, 1, 2000, NULL);   /* one-shot-ish update check kick */

	MSG msg;
	while (GetMessage(&msg, NULL, 0, 0) > 0) {   /* BLOCKS — 0% cpu idle */
		TranslateMessage(&msg);
		DispatchMessage(&msg);
	}
	free(F.px);
	return 0;
}
