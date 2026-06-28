#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <time.h>
#include "milna.h"
#include "microui.h"
#include "audio.h"
#include "aproc.h"
#include "net.h"
#include "vid.h"
#include "cap.h"
#include "cam.h"
#include "update.h"

int milna_vbitrate(int base) { return base; }
#include "atlas.inl"   /* ATLAS_*, atlas_texture[], atlas[] */

#define MAX_LIST 8     /* roster lines shown in the ui */

static struct {
	mu_Context mu;
	char server[96];
	char room[64];
	char name[32];
	int in_call;
	int muted;
	int deaf;                     /* deafened: mic off + all others silenced */
	int cam_preview;              /* camera on before joining (landing preview) */
	int dirty;
	int show_dev;                 /* devices panel open */
	char devs[2][12][64];         /* [capture][i] cached names */
	int ndev[2];          /* set when state/input changed; drives redraw */
} A = { .server = "rsap.sh", .room = "lobby",
        .name = "anon", .dirty = 1 };


#ifdef _WIN32
#include <direct.h>
#define mkdir(p, m) _mkdir(p)
#else
#include <sys/stat.h>
#endif

static void conf_path(char *out, size_t cap) {
#ifdef _WIN32
	const char *a = getenv("APPDATA");
	snprintf(out, cap, "%s/milna/rc", a ? a : ".");
#else
	const char *x = getenv("XDG_CONFIG_HOME");
	if (x && x[0]) snprintf(out, cap, "%s/milna/rc", x);
	else snprintf(out, cap, "%s/.config/milna/rc",
	              getenv("HOME") ? getenv("HOME") : ".");
#endif
}

static void conf_load(void) {
	char p[512]; conf_path(p, sizeof(p));
	FILE *f = fopen(p, "r");
	if (!f) { fprintf(stderr, "[milna] no config at %s (first run?)\n", p); return; }
	fprintf(stderr, "[milna] config loaded from %s\n", p);
	char line[256];
	while (fgets(line, sizeof(line), f)) {
		char *nl = strchr(line, '\n'); if (nl) *nl = 0;
		char *eq = strchr(line, '='); if (!eq) continue;
		*eq = 0;
		const char *k = line, *v = eq + 1;
		if      (!strcmp(k, "server")) snprintf(A.server, sizeof(A.server), "%s", v);
		else if (!strcmp(k, "room"))   snprintf(A.room, sizeof(A.room), "%s", v);
		else if (!strcmp(k, "name"))   snprintf(A.name, sizeof(A.name), "%s", v);
		else if (!strcmp(k, "in"))     audio_select_by_name(1, v);
		else if (!strcmp(k, "out"))    audio_select_by_name(0, v);
	}
	fclose(f);
}

static void conf_save(void) {
	char p[512]; conf_path(p, sizeof(p));
	char d[512];
#ifdef _WIN32
	snprintf(d, sizeof(d), "%s/milna", getenv("APPDATA") ? getenv("APPDATA") : ".");
	mkdir(d, 0755);
#else
	const char *x = getenv("XDG_CONFIG_HOME");
	if (x && x[0]) snprintf(d, sizeof(d), "%s", x);
	else snprintf(d, sizeof(d), "%s/.config",
	              getenv("HOME") ? getenv("HOME") : ".");
	mkdir(d, 0755);
	strncat(d, "/milna", sizeof(d) - strlen(d) - 1);
	mkdir(d, 0755);
#endif
	FILE *f = fopen(p, "w");
	if (!f) { fprintf(stderr, "[milna] cannot write config %s\n", p); return; }
	fprintf(f, "server=%s\nroom=%s\nname=%s\nin=%s\nout=%s\n",
	        A.server, A.room, A.name,
	        audio_sel_name(1), audio_sel_name(0));
	fclose(f);
	fprintf(stderr, "[milna] config saved to %s\n", p);
}

typedef struct {
	vid_dec *dec;
	uint8_t *px;          /* tight BGRA, w*h*4 */
	int w, h;
	long last;            /* ms timestamp of the latest frame */
	long painted;         /* last frame stamp actually blitted */
	long started;        

} vstream;
#define VS_MAX 16
#define PREVIEW_SLOT (VS_MAX - 1)   /* local self-preview before joining */
#define STREAM_TTL 3000   /* hide a stream after 3s of silence */
static vstream s_cam[VS_MAX], s_scr[VS_MAX];
static pthread_mutex_t vs_mu = PTHREAD_MUTEX_INITIALIZER;

static struct {
	mu_Rect big; int big_live;
	mu_Rect tile[VS_MAX]; int tile_slot[VS_MAX]; int ntile;
} share_hits;

static struct {
	mu_Rect bar[VS_MAX]; int slot[VS_MAX]; int n;
} vol_hits;
static int vol_drag_slot = -1;   /* slot whose slider is being dragged */
static int pin_slot = -1;        /* -1 = auto (freshest wins) */
static int mouse_x = -1, mouse_y = -1;

static int in_rect(mu_Rect r, int x, int y) {
	return x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h;
}

static long now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void vs_store(vstream *s, const uint8_t *bgra, int w, int h);

static void on_video(int slot, const uint8_t *frame, int len, int is_key,
                     int is_screen, void *user) {
	(void)is_key; (void)user;
	if (slot < 0 || slot >= VS_MAX) return;
	enum { DW = 1920, DH = 1080 };
	static uint8_t *scratch;           /* one net thread: shared is fine */
	if (!scratch) scratch = malloc((size_t)DW * DH * 4);
	if (!scratch) return;
	vstream *s = is_screen ? &s_scr[slot] : &s_cam[slot];
	if (!s->dec) { s->dec = vid_dec_new(); if (!s->dec) return; }
	int w, h;
	if (vid_dec_frame(s->dec, frame, len, scratch, DW * DH * 4, &w, &h) != 1)
		return;
	vs_store(s, scratch, w, h);
}

/* store one BGRA frame into a stream slot (decoded or local preview) */
static void vs_store(vstream *s, const uint8_t *bgra, int w, int h) {
	long now = now_ms();
	pthread_mutex_lock(&vs_mu);
	int was_live = s->px && (now - s->last < STREAM_TTL);
	if (!s->px || s->w != w || s->h != h) {
		free(s->px);
		s->px = malloc((size_t)w * h * 4);
		s->w = w; s->h = h;
	}
	if (s->px) {
		memcpy(s->px, bgra, (size_t)w * h * 4);
		s->last = now;
		if (!was_live) s->started = now;
	}
	pthread_mutex_unlock(&vs_mu);
	static long last_inv;
	if (now - last_inv >= 50) { last_inv = now; plat_invalidate(); }
}

void ui_local_video(const uint8_t *bgra, int w, int h, int is_screen) {
	int sl = net_self_slot();
	if (sl < 0) sl = PREVIEW_SLOT;   /* pre-join: dedicated preview slot */
	if (sl < 0 || sl >= VS_MAX || !bgra) return;
	vs_store(is_screen ? &s_scr[sl] : &s_cam[sl], bgra, w, h);
}

void streams_drop_slot(int slot) {
	if (slot < 0 || slot >= VS_MAX) return;
	pthread_mutex_lock(&vs_mu);
	if (s_cam[slot].dec) vid_dec_del(s_cam[slot].dec);
	free(s_cam[slot].px);
	if (s_scr[slot].dec) vid_dec_del(s_scr[slot].dec);
	free(s_scr[slot].px);
	memset(&s_cam[slot], 0, sizeof(vstream));
	memset(&s_scr[slot], 0, sizeof(vstream));
	pthread_mutex_unlock(&vs_mu);
}

static void streams_clear(void) {
	pthread_mutex_lock(&vs_mu);
	for (int i = 0; i < VS_MAX; i++) {
		vid_dec_del(s_cam[i].dec); free(s_cam[i].px);
		vid_dec_del(s_scr[i].dec); free(s_scr[i].px);
		memset(&s_cam[i], 0, sizeof(vstream));
		memset(&s_scr[i], 0, sizeof(vstream));
	}
	pthread_mutex_unlock(&vs_mu);
}



static int text_width(mu_Font font, const char *s, int len) {
	(void)font; int w = 0;
	if (len < 0) len = (int)strlen(s);
	for (const char *p = s; *p && len--; p++) {
		unsigned char c = (unsigned char)*p;
		if (c < 32 || c > 126) continue;   /* skip non-ascii (no glyph) */
		w += atlas[ATLAS_FONT + c].w;
	}
	return w;
}
static int text_height(mu_Font font) { (void)font; return 18; }

static inline uint32_t blend(uint32_t dst, mu_Color c, unsigned cov) {
	/* cov 0..255 modulates c.a; classic over operator, per channel */
	unsigned a = (c.a * cov) / 255; if (!a) return dst;
	unsigned dr = (dst >> 16) & 0xff, dg = (dst >> 8) & 0xff, db = dst & 0xff;
	unsigned r = (c.r * a + dr * (255 - a)) / 255;
	unsigned g = (c.g * a + dg * (255 - a)) / 255;
	unsigned b = (c.b * a + db * (255 - a)) / 255;
	return 0xff000000u | (r << 16) | (g << 8) | b;
}

static fb *FB;          /* current target during rasterize */
static mu_Rect CLIP;    /* active clip rect */

static inline int clip_test(int x, int y) {
	return x >= CLIP.x && y >= CLIP.y &&
	       x < CLIP.x + CLIP.w && y < CLIP.y + CLIP.h;
}

static void draw_rect(mu_Rect r, mu_Color c) {
	int x0 = r.x, y0 = r.y, x1 = r.x + r.w, y1 = r.y + r.h;
	if (x0 < CLIP.x) x0 = CLIP.x;
	if (y0 < CLIP.y) y0 = CLIP.y;
	if (x1 > CLIP.x + CLIP.w) x1 = CLIP.x + CLIP.w;
	if (y1 > CLIP.y + CLIP.h) y1 = CLIP.y + CLIP.h;
	if (x0 < 0) x0 = 0;
	if (y0 < 0) y0 = 0;
	if (x1 > FB->w) x1 = FB->w;
	if (y1 > FB->h) y1 = FB->h;
	for (int y = y0; y < y1; y++) {
		uint32_t *row = FB->px + (size_t)y * FB->w;
		for (int x = x0; x < x1; x++) row[x] = blend(row[x], c, 255);
	}
}

static void draw_atlas(mu_Rect src, int dx, int dy, mu_Color c) {
	for (int sy = 0; sy < src.h; sy++) {
		int y = dy + sy; if (y < 0 || y >= FB->h) continue;
		const unsigned char *srow = atlas_texture + (src.y + sy) * ATLAS_WIDTH + src.x;
		uint32_t *drow = FB->px + (size_t)y * FB->w;
		for (int sx = 0; sx < src.w; sx++) {
			int x = dx + sx; if (x < 0 || x >= FB->w) continue;
			if (!clip_test(x, y)) continue;
			unsigned cov = srow[sx];
			if (cov) drow[x] = blend(drow[x], c, cov);
		}
	}
}

static void draw_text(const char *s, mu_Vec2 pos, mu_Color c) {
	int dx = pos.x;
	for (const char *p = s; *p; p++) {
		unsigned char ch = (unsigned char)*p;
		if (ch < 32 || ch > 126) continue;   /* no glyph; skip (was OOB) */
		mu_Rect src = atlas[ATLAS_FONT + ch];
		draw_atlas(src, dx, pos.y, c);
		dx += src.w;
	}
}

static void draw_icon(int id, mu_Rect r, mu_Color c) {
	mu_Rect src = atlas[id];
	int dx = r.x + (r.w - src.w) / 2, dy = r.y + (r.h - src.h) / 2;
	draw_atlas(src, dx, dy, c);
}

static void build(void) {
	mu_Context *ctx = &A.mu;
	mu_begin(ctx);
	mu_Container *win = mu_get_container(ctx, "milna");
	win->rect = mu_rect(0, 0, FB->w, FB->h);
	if (mu_begin_window_ex(ctx, "milna", win->rect,
	        MU_OPT_NOCLOSE | MU_OPT_NORESIZE | MU_OPT_NOTITLE | MU_OPT_NOFRAME)) {
		mu_layout_row(ctx, 1, (int[]){ -1 }, 0);
		mu_label(ctx, A.in_call ? "status: in call" : "status: idle");
		if (update_ready()) {
			char b[80];
			snprintf(b, sizeof(b),
			    "update %s downloaded - quit & reopen to apply",
			    update_latest_version());
			mu_layout_row(ctx, 1, (int[]){ -1 }, 0);
			mu_label(ctx, b);
		}
		mu_layout_row(ctx, 2, (int[]){ 80, -1 }, 0);
		mu_label(ctx, "server");
		if (mu_textbox(ctx, A.server, sizeof(A.server)) & MU_RES_CHANGE) A.dirty = 1;
		mu_label(ctx, "room");
		if (mu_textbox(ctx, A.room, sizeof(A.room)) & MU_RES_CHANGE) A.dirty = 1;
		mu_label(ctx, "name");
		if (mu_textbox(ctx, A.name, sizeof(A.name)) & MU_RES_CHANGE) A.dirty = 1;
		int half = (FB->w - 3 * ctx->style->spacing) / 2;
		mu_layout_row(ctx, 2, (int[]){ half, -1 }, 0);
		if (mu_button(ctx, A.in_call ? "leave" : "join")) {
			if (!A.in_call) {
				conf_save();
				if (net_join(A.server, A.room, A.name) == 0) {
					A.in_call = 1;
					net_set_video_handler(on_video, NULL);
					/* announce current mute/deafen on join */
					net_announce_state(A.muted, A.deaf);
				}
			} else {
				conf_save();   /* fields may have been edited mid-call */
				cap_stop();
				if (!A.cam_preview) cam_stop();
				net_leave(); A.in_call = 0;
				streams_clear();
				pin_slot = -1;
			}
			A.dirty = 1;
		}
		if (mu_button(ctx, A.show_dev ? "devices: hide" : "devices")) {
			A.show_dev = !A.show_dev;
			if (A.show_dev) {       /* refresh lists on open */
				A.ndev[1] = audio_list(1, A.devs[1], 12);
				A.ndev[0] = audio_list(0, A.devs[0], 12);
			}
			A.dirty = 1;
		}

		/* ROW 2: mute + deafen */
		mu_layout_row(ctx, 2, (int[]){ half, -1 }, 0);
		if (mu_button(ctx, A.muted ? "unmute" : "mute")) {
			A.muted = !A.muted;
			if (!A.muted && A.deaf) { A.deaf = 0; audio_set_deafened(0); }
			audio_set_muted(A.muted);
			if (A.in_call) net_announce_state(A.muted, A.deaf);
			A.dirty = 1;
		}
		if (mu_button(ctx, A.deaf ? "undeafen" : "deafen")) {
			A.deaf = !A.deaf;
			audio_set_deafened(A.deaf);
			/* deafen implies mic muted too (hear nothing, say nothing) */
			if (A.deaf) { A.muted = 1; }
			else        { A.muted = 0; }
			audio_set_muted(A.muted);
			if (A.in_call) net_announce_state(A.muted, A.deaf);
			A.dirty = 1;
		}

		/* ROW 3: share screen + camera */
		mu_layout_row(ctx, 2, (int[]){ half, -1 }, 0);
		if (A.in_call) {
			if (mu_button(ctx, cap_active() ? "stop share" : "share screen")) {
				if (!cap_active()) {
					if (cap_start() != 0)
						fprintf(stderr, "[milna] share unavailable on this platform\n");
				} else cap_stop();
				A.dirty = 1;
			}
		} else {
			/* pre-join: screenshare disabled, labelled (not in call) */
			if (mu_button(ctx, "screenshare (not in call)")) {
			}
		}
		if (mu_button(ctx, cam_active() ? "stop camera" : "camera")) {
			if (!cam_active()) {
				if (cam_start() != 0)
					fprintf(stderr, "[milna] camera unavailable on this platform\n");
				else if (!A.in_call) A.cam_preview = 1;  /* landing preview */
			} else { cam_stop(); A.cam_preview = 0; }
			A.dirty = 1;
		}

		if (A.show_dev) {
			for (int cap = 1; cap >= 0; cap--) {
				char hdr[80];
				const char *cur = audio_sel_name(cap);
				snprintf(hdr, sizeof(hdr), "%s: %s",
				         cap ? "input" : "output", cur[0] ? cur : "default");
				mu_layout_row(ctx, 1, (int[]){ -1 }, 0);
				mu_label(ctx, hdr);
				for (int i = 0; i < A.ndev[cap]; i++) {
					mu_push_id(ctx, &cap, sizeof(cap));
					if (mu_button(ctx, A.devs[cap][i])) {
						audio_select(cap, i);
						conf_save();
					}
					mu_pop_id(ctx);
				}
			}
		}
		mu_end_window(ctx);
	}
	mu_end(ctx);
}

static void rasterize(void) {
	uint32_t bg = 0xff1d1d1du;
	for (int i = 0; i < FB->w * FB->h; i++) FB->px[i] = bg;
	CLIP = mu_rect(0, 0, FB->w, FB->h);
	mu_Command *cmd = NULL;
	while (mu_next_command(&A.mu, &cmd)) {
		switch (cmd->type) {
			case MU_COMMAND_RECT: draw_rect(cmd->rect.rect, cmd->rect.color); break;
			case MU_COMMAND_TEXT: draw_text(cmd->text.str, cmd->text.pos, cmd->text.color); break;
			case MU_COMMAND_ICON: draw_icon(cmd->icon.id, cmd->icon.rect, cmd->icon.color); break;
			case MU_COMMAND_CLIP: CLIP = cmd->clip.rect; break;
		}
	}
	{
		char ver[32];
		snprintf(ver, sizeof(ver), "v%s", MILNA_VERSION);
		int vw = text_width(NULL, ver, (int)strlen(ver));
		CLIP = mu_rect(0, 0, FB->w, FB->h);
		draw_text(ver, mu_vec2(FB->w - vw - 8, 6), mu_color(120, 120, 120, 255));
	}
}
void ui_mark_dirty(void) { A.dirty = 1; }

void ui_init(void) {
	update_init(MILNA_VERSION);
	mu_init(&A.mu);
	A.mu.text_width = text_width;
	A.mu.text_height = text_height;
	A.mu.style->colors[MU_COLOR_TEXT]     = mu_color(0xdd, 0xdd, 0xdd, 0xff);
	A.mu.style->colors[MU_COLOR_WINDOWBG] = mu_color(29, 29, 29, 0xff);
	conf_load();   
}

void ui_input(const in_event *e) {
	mu_Context *ctx = &A.mu;
	if (e->kind == M_MOVE) { mouse_x = e->x; mouse_y = e->y; A.dirty = 1; }
	if (e->kind == M_DOWN && e->btn == MU_MOUSE_LEFT && A.in_call) {
		int on_slider = 0;
		for (int i = 0; i < vol_hits.n; i++) {
			if (in_rect(vol_hits.bar[i], e->x, e->y)) {
				vol_drag_slot = vol_hits.slot[i];
				int rel = e->x - vol_hits.bar[i].x;
				int pct = rel * 200 / vol_hits.bar[i].w;  /* 0..200% */
				if (vol_drag_slot >= 100)
					audio_share_set_gain(vol_drag_slot - 100, pct);
				else audio_set_gain(vol_drag_slot, pct);
				on_slider = 1; A.dirty = 1;
				break;
			}
		}
		if (!on_slider) {       /* not a slider click -> pin logic */
			if (share_hits.big_live && in_rect(share_hits.big, e->x, e->y))
				pin_slot = -1;
			for (int i = 0; i < share_hits.ntile; i++)
				if (in_rect(share_hits.tile[i], e->x, e->y))
					pin_slot = share_hits.tile_slot[i];
		}
	}
	if (e->kind == M_MOVE && vol_drag_slot >= 0) {   /* dragging */
		for (int i = 0; i < vol_hits.n; i++)
			if (vol_hits.slot[i] == vol_drag_slot) {
				int rel = e->x - vol_hits.bar[i].x;
				int pct = rel * 200 / vol_hits.bar[i].w;
				if (pct < 0) pct = 0;
				if (pct > 200) pct = 200;
				if (vol_drag_slot >= 100)
					audio_share_set_gain(vol_drag_slot - 100, pct);
				else audio_set_gain(vol_drag_slot, pct);
				A.dirty = 1;
				break;
			}
	}
	if (e->kind == M_UP) vol_drag_slot = -1;
	switch (e->kind) {
		case M_MOVE: mu_input_mousemove(ctx, e->x, e->y); break;
		case M_DOWN: mu_input_mousedown(ctx, e->x, e->y, e->btn); break;
		case M_UP:   mu_input_mouseup(ctx, e->x, e->y, e->btn); break;
		case M_TEXT: mu_input_text(ctx, e->text); break;
		case M_KEY_DOWN: mu_input_keydown(ctx, e->key); break;
		case M_KEY_UP:   mu_input_keyup(ctx, e->key); break;
	}
	A.dirty = 1;   /* any input may change the ui */
}

int ui_needs_redraw(void) { return A.dirty; }

#define CONTROLS_H 230
static int controls_h_now = CONTROLS_H;

static void px_fill(mu_Rect r, uint32_t col) {
	int x0 = r.x < 0 ? 0 : r.x, y0 = r.y < 0 ? 0 : r.y;
	int x1 = r.x + r.w > FB->w ? FB->w : r.x + r.w;
	int y1 = r.y + r.h > FB->h ? FB->h : r.y + r.h;
	for (int y = y0; y < y1; y++) {
		uint32_t *row = FB->px + (size_t)y * FB->w;
		for (int x = x0; x < x1; x++) row[x] = col;
	}
}

static void blit_scaled_bg(const uint8_t *src, int sw, int sh, mu_Rect r,
                           uint32_t bg) {
	static int xmap[3840];
	if (r.w < 8 || r.h < 8 || sw <= 0 || sh <= 0) return;
	int dw = r.w, dh = sh * r.w / sw;
	if (dh > r.h) { dh = r.h; dw = sw * r.h / sh; }
	if (dw > 3840) dw = 3840;
	int ox = r.x + (r.w - dw) / 2, oy = r.y + (r.h - dh) / 2;
	if (ox > r.x)  px_fill(mu_rect(r.x, r.y, ox - r.x, r.h), bg);
	if (ox + dw < r.x + r.w)
		px_fill(mu_rect(ox + dw, r.y, r.x + r.w - ox - dw, r.h), bg);
	if (oy > r.y)  px_fill(mu_rect(r.x, r.y, r.w, oy - r.y), bg);
	if (oy + dh < r.y + r.h)
		px_fill(mu_rect(r.x, oy + dh, r.w, r.y + r.h - oy - dh), bg);
	for (int x = 0; x < dw; x++) xmap[x] = x * sw / dw;
	for (int y = 0; y < dh; y++) {
		int dy = oy + y;
		if (dy < 0 || dy >= FB->h) continue;
		const uint32_t *srow = (const uint32_t *)src + (size_t)(y * sh / dh) * sw;
		uint32_t *dst = FB->px + (size_t)dy * FB->w;
		for (int x = 0; x < dw; x++) {
			int dx = ox + x;
			if (dx >= 0 && dx < FB->w) dst[dx] = srow[xmap[x]];
		}
	}
}

static void hover_border(mu_Rect t) {
	if (!in_rect(t, mouse_x, mouse_y)) return;
	uint32_t c = 0xffdddddd;
	px_fill(mu_rect(t.x, t.y, t.w, 2), c);
	px_fill(mu_rect(t.x, t.y + t.h - 2, t.w, 2), c);
	px_fill(mu_rect(t.x, t.y, 2, t.h), c);
	px_fill(mu_rect(t.x + t.w - 2, t.y, 2, t.h), c);
}

static void tile_volume_ex(mu_Rect t, int slot, int is_screen) {
	if (slot < 0 || slot >= VS_MAX) return;
	if (!in_rect(t, mouse_x, mouse_y)) return;     /* hover only */
	int pad = 8, bh = 6;
	mu_Rect bar = mu_rect(t.x + pad, t.y + t.h - pad - bh,
	                      t.w - 2 * pad, bh);
	if (bar.w < 20) return;
	int g = is_screen ? audio_share_get_gain(slot) : audio_get_gain(slot);
	int fillw = bar.w * g / 200;
	px_fill(bar, 0xff333333);                       /* track */
	px_fill(mu_rect(bar.x, bar.y, fillw, bh), 0xffdddddd);  /* level */
	/* knob */
	px_fill(mu_rect(bar.x + fillw - 1, bar.y - 2, 3, bh + 4), 0xffffffff);
	if (vol_hits.n < VS_MAX) {
		vol_hits.bar[vol_hits.n] = bar;
		vol_hits.slot[vol_hits.n] = is_screen ? slot + 100 : slot;
		vol_hits.n++;
	}
}

static void tile_volume(mu_Rect t, int slot) { tile_volume_ex(t, slot, 0); }

static void tile_label(mu_Rect t, const char *name) {
	CLIP = t;
	draw_text(name, mu_vec2(t.x + 4, t.y + 4), mu_color(221, 221, 221, 255));
	CLIP = mu_rect(0, 0, FB->w, FB->h);
}

static void tile_status(mu_Rect t, int muted, int deaf) {
	const char *s = deaf ? "deafened" : muted ? "muted" : NULL;
	if (!s) return;
	CLIP = t;
	int tw = text_width(NULL, s, (int)strlen(s));
	draw_text(s, mu_vec2(t.x + t.w - tw - 6, t.y + t.h - 18),
	          mu_color(230, 64, 64, 255));   /* red */
	CLIP = mu_rect(0, 0, FB->w, FB->h);
}

static void render_call_view(int all) {
	long now = now_ms();
	int slots[VS_MAX]; char names[VS_MAX][32];
	int np = A.in_call ? net_peers(slots, names, VS_MAX) : 0;

	mu_Rect area = mu_rect(0, controls_h_now, FB->w, FB->h - controls_h_now);
	if (area.h < 40) return;

	pthread_mutex_lock(&vs_mu);

	int self_sl = net_self_slot();
	int live[VS_MAX], nlive = 0, freshest = -1; long best = 0;
	for (int i = 0; i < VS_MAX; i++)
		if (s_scr[i].px && now - s_scr[i].last < STREAM_TTL) {
			live[nlive++] = i;
			if (s_scr[i].started > best) {   /* newest START pins */
				freshest = i; best = s_scr[i].started;
			}
		}
	int pin = -1;
	if (pin_slot >= 0 && s_scr[pin_slot].px &&
	    now - s_scr[pin_slot].last < STREAM_TTL) pin = pin_slot;
	else pin = freshest;

	share_hits.big_live = 0;
	share_hits.ntile = 0;
	vol_hits.n = 0;

	{
		int sig = np * 31 + pin * 7 + nlive * 131 + FB->w * 3 + FB->h * 5
		        + controls_h_now * 17;
		for (int i = 0; i < np; i++) sig = sig * 33 + slots[i];
		static int last_sig;
		if (sig != last_sig) { all = 1; last_sig = sig; }
	}

	mu_Rect tiles = area;
	if (pin >= 0) {
		mu_Rect share = mu_rect(area.x, area.y, area.w, area.h * 3 / 4);
		tiles = mu_rect(area.x, area.y + share.h, area.w, area.h - share.h);
		if (all || s_scr[pin].painted != s_scr[pin].last) {
			if (all) px_fill(share, 0xff141414);
			blit_scaled_bg(s_scr[pin].px, s_scr[pin].w, s_scr[pin].h, share, 0xff141414);
			s_scr[pin].painted = s_scr[pin].last;
			if (pin == self_sl) tile_label(share, "your share");
			else for (int i = 0; i < np; i++)
				if (slots[i] == pin) { tile_label(share, names[i]); break; }
			hover_border(share);
		}
		share_hits.big = share;
		share_hits.big_live = 1;

		if (pin != self_sl)
			tile_volume_ex(share, pin, 1);
	}

	int nshare = (pin >= 0) ? nlive - 1 : 0;
	int n = np + 1 + nshare;
	int cols = (pin >= 0) ? n : (n <= 1 ? 1 : n <= 4 ? 2 : 3);
	if (cols < 1) cols = 1;
	int rows = (n + cols - 1) / cols;
	int tw = tiles.w / cols, th = tiles.h / rows;
	if (tw < 8 || th < 8) { pthread_mutex_unlock(&vs_mu); return; }
	int ti = 0;
	for (int i = 0; i < np + 1; i++, ti++) {
		mu_Rect t = mu_rect(tiles.x + (ti % cols) * tw + 1,
		                    tiles.y + (ti / cols) * th + 1, tw - 2, th - 2);
		vstream *s = NULL;
		const char *lab = NULL;
		char self[44];
		if (i == 0) {                       /* self: local camera preview */
			int ssl = self_sl >= 0 ? self_sl : PREVIEW_SLOT;
			if (ssl >= 0 && ssl < VS_MAX) s = &s_cam[ssl];
			snprintf(self, sizeof(self), "%s (you)", A.name);
			lab = self;
		} else {
			s = &s_cam[slots[i - 1]];
			lab = names[i - 1];
		}
		int live = s && s->px && now - s->last < STREAM_TTL;
		int remote_slot = (i == 0) ? -1 : slots[i - 1];
		int hov = in_rect(t, mouse_x, mouse_y);
		if (all || (live && s->painted != s->last) || hov) {
			if (all || hov) px_fill(t, 0xff202020);
			if (live) { blit_scaled_bg(s->px, s->w, s->h, t, 0xff202020);
			            s->painted = s->last; }
			tile_label(t, lab);
			if (remote_slot >= 0) tile_volume(t, remote_slot);  /* hover vol */
			/* mute/deafen status badge (bottom-right, red) */
			if (i == 0)
				tile_status(t, A.muted, A.deaf);   /* my own state */
			else {
				int st = net_peer_state(remote_slot);
				tile_status(t, st & 1, st & 2);
			}
		}
	}
	for (int k = 0; k < nlive && pin >= 0; k++) {
		int sl = live[k];
		if (sl == pin) continue;
		mu_Rect t = mu_rect(tiles.x + (ti % cols) * tw + 1,
		                    tiles.y + (ti / cols) * th + 1, tw - 2, th - 2);
		ti++;
		if (all || s_scr[sl].painted != s_scr[sl].last) {
			blit_scaled_bg(s_scr[sl].px, s_scr[sl].w, s_scr[sl].h, t, 0xff141414);
			s_scr[sl].painted = s_scr[sl].last;
			char lab[44] = "share";
			if (sl == self_sl) snprintf(lab, sizeof(lab), "you (share)");
			else for (int i = 0; i < np; i++)
				if (slots[i] == sl) {
					snprintf(lab, sizeof(lab), "%s (share)", names[i]);
					break;
				}
			tile_label(t, lab);
			hover_border(t);
		}
		share_hits.tile[share_hits.ntile] = t;
		share_hits.tile_slot[share_hits.ntile] = sl;
		share_hits.ntile++;
	}
	pthread_mutex_unlock(&vs_mu);
}

void ui_frame(fb *f) {
	controls_h_now = CONTROLS_H;
	if (A.show_dev)
		controls_h_now += 60 + 26 * (A.ndev[0] + A.ndev[1]);
	static uint32_t *last_px;
	static int last_w, last_h;
	int fb_changed = (f->px != last_px || f->w != last_w || f->h != last_h);
	FB = f;
	if (A.dirty || fb_changed) {
		build();
		rasterize();          /* repaints the whole window background */
		render_call_view(1);  /* so the call view must repaint fully */
		last_px = f->px; last_w = f->w; last_h = f->h;
		A.dirty = 0;
	} else {
		render_call_view(0);  /* only streams with new frames re-blit */
	}
}
