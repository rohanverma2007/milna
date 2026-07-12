#include <FL/Fl.H>
#include <FL/Fl_Double_Window.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Box.H>
#include <FL/fl_draw.H>
#include <atomic>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <direct.h>
#define mkdir(p, m) _mkdir(p)
#else
#include <sys/stat.h>
#endif

extern "C" {
#include "milna.h"
#include "audio.h"
#include "net.h"
#include "vid.h"
#include "cap.h"
#include "cam.h"
#include "update.h"
}

static struct {
	char server[96];
	char room[64];
	char name[32];
	int in_call;
	int muted;
	int deaf;
	int cam_preview;
} A = { "rsap.sh", "lobby", "anon", 0, 0, 0, 0 };

static Fl_Double_Window *W;
static Fl_Input *in_server, *in_room, *in_name;
static Fl_Button *b_join, *b_mute, *b_deaf, *b_share, *b_cam;
static Fl_Box *status_box, *banner_box;
static class CallView *call;

static void conf_dir(char *out, size_t cap) {
#ifdef _WIN32
	const char *a = getenv("APPDATA");
	snprintf(out, cap, "%s/milna", a ? a : ".");
#else
	const char *x = getenv("XDG_CONFIG_HOME");
	if (x && x[0]) snprintf(out, cap, "%s/milna", x);
	else snprintf(out, cap, "%s/.config/milna",
		getenv("HOME") ? getenv("HOME") : ".");
#endif
}

static void conf_path(char *out, size_t cap) {
	char d[480];
	conf_dir(d, sizeof(d));
	snprintf(out, cap, "%s/rc", d);
}

static void conf_load(void) {
	char p[512]; conf_path(p, sizeof(p));
	FILE *f = fopen(p, "r");
	if (!f) return;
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

static void grab_inputs(void) {
	if (!in_server) return;
	snprintf(A.server, sizeof(A.server), "%s", in_server->value());
	snprintf(A.room, sizeof(A.room), "%s", in_room->value());
	snprintf(A.name, sizeof(A.name), "%s", in_name->value());
}

static void conf_save(void) {
	char d[480];
	conf_dir(d, sizeof(d));
	char *sl = strrchr(d, '/');
	if (sl) {
		*sl = 0;
		mkdir(d, 0755);
		*sl = '/';
	}
	mkdir(d, 0755);
	char p[512];
	conf_path(p, sizeof(p));
	FILE *f = fopen(p, "w");
	if (!f) return;
	fprintf(f, "server=%s\nroom=%s\nname=%s\nin=%s\nout=%s\n",
		A.server, A.room, A.name,
		audio_sel_name(1), audio_sel_name(0));
	fclose(f);
}

static long long now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

enum { VS_MAX = 16, PREVIEW_SLOT = VS_MAX - 1, STREAM_TTL = 3000 };

typedef struct {
	vid_dec *dec;
	uint8_t *px;
	int w, h, drop;
	long long last, painted, started;
} vstream;
static vstream s_cam[VS_MAX], s_scr[VS_MAX];
static pthread_mutex_t vs_mu = PTHREAD_MUTEX_INITIALIZER;

static std::atomic<int> wake_pending;
static std::atomic<long long> last_wake;
static void frame_wake(void *);

static void vs_store(vstream *s, const uint8_t *bgra, int w, int h) {
	long long now = now_ms();
	pthread_mutex_lock(&vs_mu);
	int was_live = s->px && now - s->last < STREAM_TTL;
	if (!s->px || s->w != w || s->h != h) {
		free(s->px);
		s->px = (uint8_t *)malloc((size_t)w * h * 4);
		s->w = w; s->h = h;
	}
	if (s->px) {
		memcpy(s->px, bgra, (size_t)w * h * 4);
		s->last = now;
		if (!was_live) s->started = now;
	}
	pthread_mutex_unlock(&vs_mu);

	long long prev = last_wake.load(std::memory_order_relaxed);
	if (now - prev >= 50 && last_wake.compare_exchange_strong(prev, now))
		if (!wake_pending.exchange(1)) Fl::awake(frame_wake, NULL);
}

static void on_video(int slot, const uint8_t *frame, int len, int is_key,
	int is_screen, void *user) {
	(void)is_key; (void)user;
	if (slot < 0 || slot >= VS_MAX) return;
	enum { DW = 1920, DH = 1080 };
	static uint8_t *dbuf;
	if (!dbuf) dbuf = (uint8_t *)malloc((size_t)DW * DH * 4);
	if (!dbuf) return;
	vstream *s = is_screen ? &s_scr[slot] : &s_cam[slot];
	pthread_mutex_lock(&vs_mu);
	int dropped = s->drop; s->drop = 0;
	pthread_mutex_unlock(&vs_mu);

	if (dropped && s->dec) { vid_dec_del(s->dec); s->dec = NULL; }
	if (!s->dec) { s->dec = vid_dec_new(); if (!s->dec) return; }
	int w, h;
	if (vid_dec_frame(s->dec, frame, len, dbuf, DW * DH * 4, &w, &h) != 1)
		return;
	vs_store(s, dbuf, w, h);
}

void ui_local_video(const uint8_t *bgra, int w, int h, int is_screen) {
	int sl = net_self_slot();
	if (sl < 0) sl = PREVIEW_SLOT;
	if (sl >= VS_MAX || !bgra) return;
	vs_store(is_screen ? &s_scr[sl] : &s_cam[sl], bgra, w, h);
}

static void stream_wipe(vstream *s) {
	s->drop = 1;
	free(s->px); s->px = NULL;
	s->w = s->h = 0;
	s->last = s->painted = s->started = 0;
}

void streams_drop_slot(int slot) {
	if (slot < 0 || slot >= VS_MAX) return;
	pthread_mutex_lock(&vs_mu);
	stream_wipe(&s_cam[slot]);
	stream_wipe(&s_scr[slot]);
	pthread_mutex_unlock(&vs_mu);
}

static void streams_clear(void) {
	pthread_mutex_lock(&vs_mu);
	for (int i = 0; i < VS_MAX; i++) {
		if (s_cam[i].dec) vid_dec_del(s_cam[i].dec);
		if (s_scr[i].dec) vid_dec_del(s_scr[i].dec);
		free(s_cam[i].px); free(s_scr[i].px);
		memset(&s_cam[i], 0, sizeof(vstream));
		memset(&s_scr[i], 0, sizeof(vstream));
	}
	pthread_mutex_unlock(&vs_mu);
}

struct R { int x, y, w, h; };
static int inr(R r, int x, int y) {
	return x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h;
}
static R bar_of(R t) { R b = { t.x + 8, t.y + t.h - 14, t.w - 16, 6 }; return b; }

static uint8_t *scratch;
static int scratch_cap;

static void gray(int g) { fl_color(fl_rgb_color((uchar)g, (uchar)g, (uchar)g)); }

static void blit_frame(const uint8_t *bgra, int sw, int sh, R r, int bg) {
	gray(bg);
	int dw = r.w, dh = 0;
	if (r.w >= 8 && r.h >= 8 && sw > 0 && sh > 0) {
		dh = sh * r.w / sw;
		if (dh > r.h) { dh = r.h; dw = sw * r.h / sh; }
		if (dw > 3840) dw = 3840;
	}
	if (dw < 1 || dh < 1) { fl_rectf(r.x, r.y, r.w, r.h); return; }
	int ox = r.x + (r.w - dw) / 2, oy = r.y + (r.h - dh) / 2;
	if (ox > r.x) fl_rectf(r.x, r.y, ox - r.x, r.h);
	if (ox + dw < r.x + r.w) fl_rectf(ox + dw, r.y, r.x + r.w - ox - dw, r.h);
	if (oy > r.y) fl_rectf(r.x, r.y, r.w, oy - r.y);
	if (oy + dh < r.y + r.h) fl_rectf(r.x, oy + dh, r.w, r.y + r.h - oy - dh);
	int need = dw * dh * 3;
	if (need > scratch_cap) {
		free(scratch);
		scratch = (uint8_t *)malloc((size_t)need);
		scratch_cap = scratch ? need : 0;
	}
	if (!scratch) return;
	static int xmap[3840];
	for (int i = 0; i < dw; i++) xmap[i] = i * sw / dw;
	for (int y = 0; y < dh; y++) {
		const uint8_t *srow = bgra + (size_t)(y * sh / dh) * sw * 4;
		uint8_t *d = scratch + (size_t)y * dw * 3;
		for (int x = 0; x < dw; x++) {
			const uint8_t *p = srow + xmap[x] * 4;
			d[0] = p[2]; d[1] = p[1]; d[2] = p[0];
			d += 3;
		}
	}
	fl_draw_image(scratch, ox, oy, dw, dh, 3, 0);
}

static void tile_label(R t, const char *s) {
	gray(221);
	fl_draw(s, t.x + 4, t.y + 14);
}

static void tile_status(R t, int muted, int deaf) {
	const char *s = deaf ? "deafened" : muted ? "muted" : NULL;
	if (!s) return;
	fl_color(fl_rgb_color(230, 64, 64));
	fl_draw(s, t.x + t.w - (int)fl_width(s) - 6, t.y + t.h - 6);
}

static void vol_bar(R t, int gain) {
	R b = bar_of(t);
	if (b.w < 20) return;
	int fw = b.w * gain / 200;
	gray(51);  fl_rectf(b.x, b.y, b.w, b.h);
	gray(221); fl_rectf(b.x, b.y, fw, b.h);
	gray(255); fl_rectf(b.x + fw - 1, b.y - 2, 3, b.h + 4);
}

static void hover_border(R t) {
	gray(221);
	fl_rect(t.x, t.y, t.w, t.h);
	fl_rect(t.x + 1, t.y + 1, t.w - 2, t.h - 2);
}

class CallView : public Fl_Widget {
	R big; int big_slot; int big_on; int big_remote;
	R stile[VS_MAX]; int stile_slot[VS_MAX]; int nstile;
	R ctile[VS_MAX + 1]; int ctile_slot[VS_MAX + 1]; int nctile;
	int mx, my, hov, drag_slot;
	R drag_bar;
	int last_sig;

	int hit_id(void) {
		for (int i = 0; i < nstile; i++) if (inr(stile[i], mx, my)) return 200 + i;
		for (int i = 0; i < nctile; i++) if (inr(ctile[i], mx, my)) return 300 + i;
		if (big_on && inr(big, mx, my)) return 100;
		return -1;
	}

	void set_gain_from_x(void) {
		int pct = (Fl::event_x() - drag_bar.x) * 200 / (drag_bar.w > 0 ? drag_bar.w : 1);
		if (pct < 0) pct = 0;
		if (pct > 200) pct = 200;
		if (drag_slot >= 100) audio_share_set_gain(drag_slot - 100, pct);
		else audio_set_gain(drag_slot, pct);
	}

public:
	int pin_slot;
	CallView(int X, int Y, int Wd, int Hh) : Fl_Widget(X, Y, Wd, Hh),
		big_slot(-1), big_on(0), big_remote(0), nstile(0), nctile(0),
		mx(-1), my(-1), hov(-1), drag_slot(-1), last_sig(0), pin_slot(-1) {}

	void draw() FL_OVERRIDE {
		long long now = now_ms();
		int slots[VS_MAX]; char names[VS_MAX][32]; int pst[VS_MAX];
		int np = A.in_call ? net_peers(slots, names, VS_MAX) : 0;
		int self_sl = A.in_call ? net_self_slot() : -1;
		for (int i = 0; i < np; i++) pst[i] = net_peer_state(slots[i]);
		fl_font(FL_HELVETICA, 12);

		pthread_mutex_lock(&vs_mu);
		int lv[VS_MAX], nlive = 0, freshest = -1; long long best = 0;
		for (int i = 0; i < VS_MAX; i++)
			if (s_scr[i].px && now - s_scr[i].last < STREAM_TTL) {
				lv[nlive++] = i;
				if (s_scr[i].started > best) { freshest = i; best = s_scr[i].started; }
			}
		int pin = freshest;
		if (pin_slot >= 0 && s_scr[pin_slot].px &&
			now - s_scr[pin_slot].last < STREAM_TTL) pin = pin_slot;

		int sig = np * 31 + pin * 7 + nlive * 131 + w() * 3 + h() * 5
			+ hov * 13 + A.muted + A.deaf * 2 + A.in_call * 4;
		for (int i = 0; i < np; i++) sig = sig * 33 + slots[i] * 5 + pst[i];
		for (int i = 0; i < np + 1; i++) {
			int ssl = i == 0 ? (self_sl >= 0 ? self_sl : PREVIEW_SLOT) : slots[i - 1];
			vstream *s = &s_cam[ssl];
			sig = sig * 2 + (s->px && now - s->last < STREAM_TTL ? 1 : 0);
		}
		int full = (damage() & ~FL_DAMAGE_USER1) != 0;
		if (sig != last_sig) { full = 1; last_sig = sig; }
		if (full) { gray(29); fl_rectf(x(), y(), w(), h()); }

		big_on = 0; nstile = 0; nctile = 0;
		R area = { x(), y(), w(), h() };
		R tiles = area;
		if (pin >= 0) {
			R sh = { area.x, area.y, area.w, area.h * 3 / 4 };
			tiles.y += sh.h; tiles.h -= sh.h;
			vstream *s = &s_scr[pin];
			int hovd = inr(sh, mx, my);
			if (full || s->painted != s->last) {
				fl_push_clip(sh.x, sh.y, sh.w, sh.h);
				blit_frame(s->px, s->w, s->h, sh, 20);
				s->painted = s->last;
				const char *lab = "share";
				if (pin == self_sl) lab = "your share";
				else for (int i = 0; i < np; i++)
					if (slots[i] == pin) { lab = names[i]; break; }
				tile_label(sh, lab);
				if (hovd) {
					hover_border(sh);
					if (pin != self_sl) vol_bar(sh, audio_share_get_gain(pin));
				}
				fl_pop_clip();
			}
			big = sh; big_slot = pin; big_on = 1;
			big_remote = pin != self_sl;
		}

		int nshare = pin >= 0 ? nlive - 1 : 0;
		int n = np + 1 + nshare;
		int cols = pin >= 0 ? n : (n <= 1 ? 1 : n <= 4 ? 2 : 3);
		if (cols < 1) cols = 1;
		int rows = (n + cols - 1) / cols;
		int tw = tiles.w / cols, th = tiles.h / rows;
		if (tw < 8 || th < 8) { pthread_mutex_unlock(&vs_mu); return; }

		int ti = 0;
		for (int i = 0; i < np + 1; i++, ti++) {
			R t = { tiles.x + (ti % cols) * tw + 1,
				tiles.y + (ti / cols) * th + 1, tw - 2, th - 2 };
			vstream *s; const char *lab; char self[44];
			int rslot = -1, muted, deaf;
			if (i == 0) {
				int ssl = self_sl >= 0 ? self_sl : PREVIEW_SLOT;
				s = &s_cam[ssl];
				snprintf(self, sizeof(self), "%s (you)", A.name);
				lab = self; muted = A.muted; deaf = A.deaf;
			} else {
				rslot = slots[i - 1];
				s = &s_cam[rslot];
				lab = names[i - 1];
				muted = pst[i - 1] & 1; deaf = pst[i - 1] & 2;
			}
			int live = s->px && now - s->last < STREAM_TTL;
			if (full || (live && s->painted != s->last)) {
				fl_push_clip(t.x, t.y, t.w, t.h);
				if (full && !live) { gray(32); fl_rectf(t.x, t.y, t.w, t.h); }
				if (live) { blit_frame(s->px, s->w, s->h, t, 32); s->painted = s->last; }
				tile_label(t, lab);
				tile_status(t, muted, deaf);
				if (rslot >= 0 && inr(t, mx, my)) vol_bar(t, audio_get_gain(rslot));
				fl_pop_clip();
			}
			ctile[nctile] = t; ctile_slot[nctile++] = rslot;
		}
		for (int k = 0; k < nlive && pin >= 0; k++) {
			int sl = lv[k];
			if (sl == pin) continue;
			R t = { tiles.x + (ti % cols) * tw + 1,
				tiles.y + (ti / cols) * th + 1, tw - 2, th - 2 };
			ti++;
			vstream *s = &s_scr[sl];
			if (full || s->painted != s->last) {
				fl_push_clip(t.x, t.y, t.w, t.h);
				blit_frame(s->px, s->w, s->h, t, 20);
				s->painted = s->last;
				char lab[44] = "share";
				if (sl == self_sl) snprintf(lab, sizeof(lab), "you (share)");
				else for (int i = 0; i < np; i++)
					if (slots[i] == sl) {
						snprintf(lab, sizeof(lab), "%s (share)", names[i]);
						break;
					}
				tile_label(t, lab);
				if (inr(t, mx, my)) hover_border(t);
				fl_pop_clip();
			}
			stile[nstile] = t; stile_slot[nstile++] = sl;
		}
		pthread_mutex_unlock(&vs_mu);
	}

	int handle(int e) FL_OVERRIDE {
		switch (e) {
		case FL_ENTER: return 1;
		case FL_LEAVE:
			mx = my = -1;
			if (hov != -1) { hov = -1; redraw(); }
			return 1;
		case FL_MOVE: {
			mx = Fl::event_x(); my = Fl::event_y();
			int h2 = hit_id();
			if (h2 != hov) { hov = h2; redraw(); }
			return 1; }
		case FL_PUSH: {
			if (Fl::event_button() != FL_LEFT_MOUSE) return 1;
			mx = Fl::event_x(); my = Fl::event_y();
			for (int i = 0; i < nctile; i++)
				if (ctile_slot[i] >= 0 && inr(bar_of(ctile[i]), mx, my)) {
					drag_slot = ctile_slot[i]; drag_bar = bar_of(ctile[i]);
					set_gain_from_x(); redraw(); return 1;
				}
			if (big_on && big_remote && inr(bar_of(big), mx, my)) {
				drag_slot = big_slot + 100; drag_bar = bar_of(big);
				set_gain_from_x(); redraw(); return 1;
			}
			for (int i = 0; i < nstile; i++)
				if (inr(stile[i], mx, my)) { pin_slot = stile_slot[i]; redraw(); return 1; }
			if (big_on && inr(big, mx, my)) { pin_slot = -1; redraw(); return 1; }
			return 1; }
		case FL_DRAG:
			if (drag_slot >= 0) { set_gain_from_x(); redraw(); }
			return 1;
		case FL_RELEASE:
			drag_slot = -1;
			return 1;
		}
		return Fl_Widget::handle(e);
	}
};

static void frame_wake(void *) {
	wake_pending.store(0, std::memory_order_relaxed);
	if (call) call->damage(FL_DAMAGE_USER1);
}

static void setlab(Fl_Widget *w, const char *s) {
	if (w->label() != s) w->label(s);
}

static void sync_labels(void) {
	setlab(status_box, A.in_call ? "status: in call" : "status: idle");
	setlab(b_join, A.in_call ? "leave" : "join");
	setlab(b_mute, A.muted ? "unmute" : "mute");
	setlab(b_deaf, A.deaf ? "undeafen" : "deafen");
	setlab(b_share, cap_active() ? "stop share" : "share screen");
	setlab(b_cam, cam_active() ? "stop camera" : "camera");
	if (A.in_call) b_share->activate(); else b_share->deactivate();
}

static void join_cb(Fl_Widget *, void *) {
	if (!A.in_call) {
		grab_inputs(); conf_save();
		if (net_join(A.server, A.room, A.name) == 0) {
			A.in_call = 1;

			pthread_mutex_lock(&vs_mu);
			stream_wipe(&s_cam[PREVIEW_SLOT]);
			pthread_mutex_unlock(&vs_mu);
			net_set_video_handler(on_video, NULL);
			net_announce_state(A.muted, A.deaf);
		}
	} else {
		grab_inputs(); conf_save();
		cap_stop();
		if (!A.cam_preview) cam_stop();
		net_leave();
		A.in_call = 0;
		streams_clear();
		call->pin_slot = -1;
	}
	sync_labels(); call->redraw();
}

static void mute_cb(Fl_Widget *, void *) {
	A.muted = !A.muted;
	if (!A.muted && A.deaf) { A.deaf = 0; audio_set_deafened(0); }
	audio_set_muted(A.muted);
	if (A.in_call) net_announce_state(A.muted, A.deaf);
	sync_labels(); call->redraw();
}

static void deaf_cb(Fl_Widget *, void *) {
	A.deaf = !A.deaf;
	audio_set_deafened(A.deaf);
	A.muted = A.deaf ? 1 : 0;
	audio_set_muted(A.muted);
	if (A.in_call) net_announce_state(A.muted, A.deaf);
	sync_labels(); call->redraw();
}

static void share_cb(Fl_Widget *, void *) {
	if (!cap_active()) {
		if (cap_start() != 0)
			fprintf(stderr, "[milna] share unavailable on this platform\n");
	} else cap_stop();
	sync_labels(); call->redraw();
}

static void cam_cb(Fl_Widget *, void *) {
	if (!cam_active()) {
		if (cam_start() != 0)
			fprintf(stderr, "[milna] camera unavailable on this platform\n");
		else if (!A.in_call) A.cam_preview = 1;
	} else { cam_stop(); A.cam_preview = 0; }
	sync_labels(); call->redraw();
}

struct DevChoice : Fl_Choice {
	int cap;
	char names[12][64];
	DevChoice(int X, int Y, int Wd, int Hh, const char *L, int c)
		: Fl_Choice(X, Y, Wd, Hh, L), cap(c) { callback(pick, NULL); }
	void repop(void) {
		int n = audio_list(cap, names, 12);
		clear();

		for (int i = 0; i < n; i++) { add("x"); replace(i, names[i]); }
		value(-1);
		const char *cur = audio_sel_name(cap);
		for (int i = 0; i < n; i++)
			if (!strcmp(names[i], cur)) { value(i); break; }
	}
	int handle(int e) FL_OVERRIDE {
		if (e == FL_PUSH) repop();
		return Fl_Choice::handle(e);
	}
	static void pick(Fl_Widget *w, void *) {
		DevChoice *d = (DevChoice *)w;
		if (d->value() < 0) return;
		audio_select(d->cap, d->value());
		grab_inputs(); conf_save();
	}
};
static DevChoice *dv_in, *dv_out;

static void tick_cb(void *) {
	sync_labels();
	if (call) call->damage(FL_DAMAGE_USER1);
	Fl::repeat_timeout(1.0, tick_cb);
}

static void update_cb(void *) {
	static int kicked;
	if (!kicked) { kicked = 1; update_check_async(); }
	if (update_ready()) {
		static char b[96];
		snprintf(b, sizeof(b), "update %s downloaded, quit and reopen to apply",
			update_latest_version());
		banner_box->label(b);
		return;
	}
	Fl::repeat_timeout(2.0, update_cb);
}

static void win_cb(Fl_Widget *, void *) {
	if (Fl::event() == FL_SHORTCUT && Fl::event_key() == FL_Escape) return;
	if (A.in_call) { cap_stop(); cam_stop(); net_leave(); }
	W->hide();
}

#ifdef __APPLE__
extern "C" void update_dispatch_bg(void) {
	pthread_t t;
	if (pthread_create(&t, NULL,
		[](void *) -> void * { update_run_blocking(); return NULL; },
		NULL) == 0)
		pthread_detach(t);
}
#endif

int main(void) {
	update_init(MILNA_VERSION);
	conf_load();
	Fl::lock();
	FL_NORMAL_SIZE = 12;
	Fl::background(29, 29, 29);
	Fl::background2(45, 45, 45);
	Fl::foreground(221, 221, 221);

	const int CW = 640, CH = 560, TOP = 244;
	int half = (CW - 24) / 2;
	W = new Fl_Double_Window(CW, CH, "milna");

	status_box = new Fl_Box(8, 4, 150, 20, "status: idle");
	status_box->align(FL_ALIGN_INSIDE | FL_ALIGN_LEFT);
	banner_box = new Fl_Box(158, 4, CW - 158 - 44, 20);
	banner_box->align(FL_ALIGN_INSIDE | FL_ALIGN_LEFT);
	banner_box->labelcolor(fl_rgb_color(240, 200, 100));
	Fl_Box *ver = new Fl_Box(CW - 44, 4, 36, 20, "v" MILNA_VERSION);
	ver->align(FL_ALIGN_INSIDE | FL_ALIGN_RIGHT);
	ver->labelcolor(fl_rgb_color(120, 120, 120));

	in_server = new Fl_Input(70, 28, CW - 78, 24, "server");
	in_room   = new Fl_Input(70, 58, CW - 78, 24, "room");
	in_name   = new Fl_Input(70, 88, CW - 78, 24, "name");
	in_server->value(A.server);
	in_room->value(A.room);
	in_name->value(A.name);

	b_join  = new Fl_Button(8, 120, CW - 16, 26, "join");
	b_mute  = new Fl_Button(8, 152, half, 26, "mute");
	b_deaf  = new Fl_Button(16 + half, 152, half, 26, "deafen");
	b_share = new Fl_Button(8, 184, half, 26, "share screen");
	b_cam   = new Fl_Button(16 + half, 184, half, 26, "camera");
	b_join->callback(join_cb);
	b_mute->callback(mute_cb);
	b_deaf->callback(deaf_cb);
	b_share->callback(share_cb);
	b_cam->callback(cam_cb);

	dv_in  = new DevChoice(38, 216, half - 30, 22, "mic", 1);
	dv_out = new DevChoice(16 + half + 30, 216, half - 30, 22, "out", 0);

	call = new CallView(0, TOP, CW, CH - TOP);
	W->end();
	W->resizable(call);
	W->size_range(420, 380);
	W->callback(win_cb);

	sync_labels();
	dv_in->repop();
	dv_out->repop();

	W->show();
	Fl::add_timeout(1.0, tick_cb);
	Fl::add_timeout(2.0, update_cb);
	return Fl::run();
}
