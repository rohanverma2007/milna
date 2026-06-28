#define MA_NO_DECODING
#define MA_NO_ENCODING
#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio.h"
#include <opus/opus.h>
#include <stdatomic.h>
#include <string.h>
#include <stdlib.h>
#include "audio.h"
#include "aproc.h"

#define SR        48000
#define CH        1
#define FRAME     480            /* 10ms @ 48k — opus frame */
#define MAX_PKT   4000
#define RING_SAMP (FRAME * 64)   /* ~1.3s of buffered playback max */

static struct {
	ma_device cap_dev;   /* capture-only device */
	ma_device play_dev;  /* playback-only device */
	OpusEncoder *enc;
	OpusDecoder *dec[16];          /* one decoder per sender slot */

	int last_seq[16], expect_seq[16], have_seq[16];   /* FEC loss detect */
	audio_sink_fn sink;
	audio_sink_fn share_sink;      /* screenshare/system audio send path */
	void *user;
	atomic_int muted;
	atomic_int deafened;   /* silence ALL incoming audio */
	atomic_int reset_slot[16];  /* undeafen: clear slot state on udp thread */
	atomic_int gain[32];   /* 0-15 voice vol, 16-31 screenshare vol (percent) */
	int gain_init[32];

	_Atomic int mix[RING_SAMP];
	atomic_size_t r;               /* global read cursor (samples) */
	size_t wcur[32];               /* per-slot write cursors (0-15 voice, 16-31 share) */

	/* device selection (guarded by being main/ui-thread only) */
	ma_context ctx;
	int ctx_up;
	ma_device_id cap_id, play_id;
	int have_cap_id, have_play_id;
	char cap_name[64], play_name[64];

	/* capture accumulator */
	int16_t cap[FRAME];
	int cap_n;

	int started;
} A;

static int jb_min, jb_def, jb_max, jb_shrink_margin, jb_win;
static void jb_init_profile(void) {
	jb_min = FRAME * 4;     /* 40ms floor  — never thinner than this   */
	jb_def = FRAME * 7;     /* 70ms start  — comfortable opening cushion */
	jb_max = FRAME * 20;    /* 200ms ceiling under heavy bufferbloat    */
	jb_shrink_margin = 5;   /* need 50ms consistent surplus to shrink   */
	jb_win = 750;           /* ~7.5s adaptation: calm, shrinks rarely   */
}

#define MIX_LEAD_MIN (FRAME * 2)   /* 20ms floor (was 10 — too thin for
                                    * bursty links; caused resync glitch) */
#define MIX_LEAD_DEF (FRAME * 4)   /* 40ms starting lead per sender */
#define MIX_LEAD_MAX (FRAME * 10)  /* 100ms ceiling under heavy jitter */
#define MIX_MAXAHEAD (FRAME * 10)  /* hard backlog cap */
#define MIX_WIN      500           /* adaptation window: ~5s (slower, calmer) */

static struct {
	size_t lead[32];               /* current target lead, samples */
	long minsl[32];                /* min slack seen this window */
	int cnt[32];                   /* packets this window */
	int repos[32];                 /* repositions (audible clicks) */
} J;

static void mix_add(int slot, const int16_t *pcm, size_t n) {
	size_t r = atomic_load_explicit(&A.r, memory_order_acquire);
	size_t w = A.wcur[slot];
	int fresh = 0;
	if (J.lead[slot] == 0) { J.lead[slot] = jb_def;
	                         J.minsl[slot] = (long)RING_SAMP; fresh = 1; }

	long slack = (long)(w - r);
	int reposition = fresh || slack < (long)FRAME       /* underran (late) */
	              || slack > (long)MIX_MAXAHEAD;          /* ran away */
	if (reposition) {
		if (!fresh && slack < (long)FRAME && J.lead[slot] < jb_max) {
			J.lead[slot] += FRAME;        /* late: ask for more cushion */
			J.repos[slot]++;
		}
		w = r + J.lead[slot];
		slack = (long)J.lead[slot];
		J.minsl[slot] = (long)RING_SAMP; J.cnt[slot] = 0;
	}

	if (slack < J.minsl[slot]) J.minsl[slot] = slack;
	if (++J.cnt[slot] >= jb_win) {
		J.cnt[slot] = 0;
		if (J.minsl[slot] > (long)(J.lead[slot] + jb_shrink_margin * FRAME) &&
		    J.lead[slot] > jb_min) {
			J.lead[slot] -= FRAME;
			J.minsl[slot] = (long)RING_SAMP;
			return;        /* frame intentionally not written */
		}
		J.minsl[slot] = (long)RING_SAMP;
	}

	int g = atomic_load_explicit(&A.gain[slot], memory_order_relaxed);
	if (g == 0 && !A.gain_init[slot]) g = 100;   /* default unity */
	for (size_t i = 0; i < n; i++) {
		int v = pcm[i] * g / 100;
		atomic_fetch_add_explicit(&A.mix[(w + i) % RING_SAMP], v,
		                          memory_order_relaxed);
	}
	A.wcur[slot] = w + n;
}

static void mix_read(int16_t *dst, size_t n) {
	size_t r = atomic_load_explicit(&A.r, memory_order_relaxed);
	int loud = 0;
	for (size_t i = 0; i < n; i++) {
		int v = atomic_exchange_explicit(&A.mix[(r + i) % RING_SAMP], 0,
		                                 memory_order_relaxed);
		if (v > 500 || v < -500) loud = 1;
		dst[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
	}
	atomic_store_explicit(&A.r, r + n, memory_order_release);
	static int announced;
	if (loud && !announced) {
		fprintf(stderr, "[milna] playing remote audio\n");
		announced = 1;
	}
}

static void on_frame(int16_t *pcm) {
	if (atomic_load_explicit(&A.muted, memory_order_relaxed)) return;
	aproc_capture(pcm);   /* FRAME == APROC_FRAME == 10ms now */
	{
		static int mic_live;
		if (!mic_live)
			for (int i = 0; i < FRAME; i++)
				if (pcm[i] > 500 || pcm[i] < -500) {
					fprintf(stderr, "[milna] mic capturing (signal "
					        "detected)\n");
					mic_live = 1;
					break;
				}
	}
	uint8_t pkt[MAX_PKT];
	int n = opus_encode(A.enc, pcm, FRAME, pkt, sizeof(pkt));
	if (n > 0 && A.sink) A.sink(pkt, n, A.user);
}

static OpusEncoder *share_enc;
static OpusDecoder *share_dec[16];   /* per-slot stereo music decoders */
static _Atomic int share_audio_on;

int audio_share_start(void) {
	if (share_enc) return 0;
	int err;
	share_enc = opus_encoder_create(SR, 1, OPUS_APPLICATION_AUDIO, &err);
	if (err != OPUS_OK) { share_enc = NULL; return -1; }
	opus_encoder_ctl(share_enc, OPUS_SET_BITRATE(32000));
	opus_encoder_ctl(share_enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_MUSIC));
	opus_encoder_ctl(share_enc, OPUS_SET_INBAND_FEC(1));
	opus_encoder_ctl(share_enc, OPUS_SET_PACKET_LOSS_PERC(10));
	atomic_store(&share_audio_on, 1);
	fprintf(stderr, "[milna] share audio: encoder up (mono 32k music)\n");
	return 0;
}

void audio_share_set_sink(audio_sink_fn fn) { A.share_sink = fn; }

void audio_share_set_gain(int slot, int pct) {
	if (slot < 0 || slot >= 16) return;
	if (pct < 0) pct = 0;
	if (pct > 200) pct = 200;
	atomic_store(&A.gain[slot + 16], pct); A.gain_init[slot + 16] = 1;
}
int audio_share_get_gain(int slot) {
	if (slot < 0 || slot >= 16) return 100;
	return atomic_load(&A.gain[slot + 16]);
}

void audio_share_stop(void) {
	atomic_store(&share_audio_on, 0);
	if (share_enc) { opus_encoder_destroy(share_enc); share_enc = NULL; }
	for (int i = 0; i < 16; i++)
		if (share_dec[i]) { opus_decoder_destroy(share_dec[i]); share_dec[i] = NULL; }
}

void audio_share_feed(const int16_t *stereo, int frames) {
	if (!atomic_load_explicit(&share_audio_on, memory_order_relaxed)) return;
	if (!share_enc || frames != FRAME) return;
	/* downmix interleaved stereo capture -> mono for the 32k mono encoder */
	int16_t mono[FRAME];
	for (int i = 0; i < FRAME; i++)
		mono[i] = (int16_t)(((int)stereo[2*i] + stereo[2*i+1]) / 2);
	uint8_t pkt[MAX_PKT];
	int n = opus_encode(share_enc, mono, FRAME, pkt, sizeof(pkt));
	if (n > 0 && A.share_sink) {
		static int sent;
		if (sent == 0)
			fprintf(stderr, "[milna] share audio: first frame SENT (%d b)\n", n);
		if ((++sent % 500) == 0)   /* ~every 5s */
			fprintf(stderr, "[milna] share audio: sent %d frames\n", sent);
		A.share_sink(pkt, n, A.user);
	}
}

static void cap_cb(ma_device *d, void *out, const void *in, ma_uint32 nframes) {
	(void)d; (void)out;
	const int16_t *mic = (const int16_t *)in;
	for (ma_uint32 i = 0; i < nframes; i++) {
		A.cap[A.cap_n++] = mic ? mic[i] : 0;
		if (A.cap_n == FRAME) { on_frame(A.cap); A.cap_n = 0; }
	}
}
static void play_cb(ma_device *d, void *out, const void *in, ma_uint32 nframes) {
	(void)d; (void)in;
	int16_t *spk = (int16_t *)out;
	static int logged;
	if (!logged) {
		fprintf(stderr, "[milna] playback callback: %u frames/call\n",
		        (unsigned)nframes);
		logged = 1;
	}
	mix_read(spk, nframes);   /* drains nframes samples; grid-independent */

	if (atomic_load_explicit(&A.deafened, memory_order_relaxed))
		memset(spk, 0, (size_t)nframes * sizeof(int16_t));

	static int16_t ref[APROC_FRAME];
	static int ref_n = 0;
	for (ma_uint32 i = 0; i < nframes; i++) {
		ref[ref_n++] = spk[i];
		if (ref_n == APROC_FRAME) { aproc_playback(ref); ref_n = 0; }
	}
}

/* ---- public api ---- */
static int ensure_ctx(void) {
	if (A.ctx_up) return 0;
	if (ma_context_init(NULL, 0, NULL, &A.ctx) != MA_SUCCESS) return -1;
	A.ctx_up = 1;
	return 0;
}

int audio_list(int capture, char names[][64], int max) {
	if (ensure_ctx() != 0) return 0;
	ma_device_info *pi, *ci;
	ma_uint32 pn, cn;
	if (ma_context_get_devices(&A.ctx, &pi, &pn, &ci, &cn) != MA_SUCCESS)
		return 0;
	ma_device_info *src = capture ? ci : pi;
	int n = (int)(capture ? cn : pn);
	if (n > max) n = max;
	for (int i = 0; i < n; i++)
		snprintf(names[i], 64, "%s", src[i].name);
	return n;
}

static int select_apply(int capture, const ma_device_info *info) {
	if (!info && !(capture ? A.have_cap_id : A.have_play_id))
		return 0;
	if (capture) {
		if (info) { A.cap_id = info->id; A.have_cap_id = 1;
		            snprintf(A.cap_name, 64, "%s", info->name); }
		else      { A.have_cap_id = 0; A.cap_name[0] = 0; }
	} else {
		if (info) { A.play_id = info->id; A.have_play_id = 1;
		            snprintf(A.play_name, 64, "%s", info->name); }
		else      { A.have_play_id = 0; A.play_name[0] = 0; }
	}
	if (A.started) {                 /* live switch: restart on new device */
		audio_sink_fn s = A.sink; void *u = A.user;
		int muted = atomic_load(&A.muted);
		audio_stop();
		int r = audio_start(s, u);
		atomic_store(&A.muted, muted);
		if (r != 0)
			fprintf(stderr, "[milna] AUDIO RESTART FAILED (%d) — "
			        "no devices running\n", r);
		return r;
	}
	return 0;
}

int audio_select(int capture, int idx) {
	if (ensure_ctx() != 0) return -1;
	if (idx < 0) return select_apply(capture, NULL);
	ma_device_info *pi, *ci; ma_uint32 pn, cn;
	if (ma_context_get_devices(&A.ctx, &pi, &pn, &ci, &cn) != MA_SUCCESS)
		return -1;
	ma_device_info *src = capture ? ci : pi;
	int n = (int)(capture ? cn : pn);
	if (idx >= n) return -1;
	return select_apply(capture, &src[idx]);
}

int audio_select_by_name(int capture, const char *name) {
	if (!name || !name[0]) return audio_select(capture, -1);
	if (ensure_ctx() != 0) return -1;
	ma_device_info *pi, *ci; ma_uint32 pn, cn;
	if (ma_context_get_devices(&A.ctx, &pi, &pn, &ci, &cn) != MA_SUCCESS)
		return -1;
	ma_device_info *src = capture ? ci : pi;
	int n = (int)(capture ? cn : pn);
	for (int i = 0; i < n; i++)
		if (!strcmp(src[i].name, name))
			return select_apply(capture, &src[i]);
	return -1;   /* device not present right now; default stays */
}

const char *audio_sel_name(int capture) {
	return capture ? A.cap_name : A.play_name;
}

int audio_start(audio_sink_fn sink, void *user) {
	int err;
	jb_init_profile();   /* fixed stability-leaning jitter bounds */
	memset(&A.cap, 0, sizeof(A.cap));
	A.sink = sink; A.user = user; A.cap_n = 0;
	atomic_store(&A.muted, 0);

	A.enc = opus_encoder_create(SR, CH, OPUS_APPLICATION_VOIP, &err);
	if (err != OPUS_OK) return -1;
	opus_encoder_ctl(A.enc, OPUS_SET_BITRATE(32000));   /* fuller voice */
	opus_encoder_ctl(A.enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
	opus_encoder_ctl(A.enc, OPUS_SET_INBAND_FEC(1));
	opus_encoder_ctl(A.enc, OPUS_SET_PACKET_LOSS_PERC(25));
	opus_encoder_ctl(A.enc, OPUS_SET_DTX(0));
	if (aproc_init() != 0) return -5;
	atomic_store(&A.r, 0);
	for (int i = 0; i < RING_SAMP; i++) atomic_store(&A.mix[i], 0);
	memset(A.wcur, 0, sizeof(A.wcur));
	memset(&J, 0, sizeof(J));
	for (int i = 0; i < 32; i++) { A.gain[i] = 100; A.gain_init[i] = 1; }

	if (ensure_ctx() != 0) return -7;
	ma_device_config cc = ma_device_config_init(ma_device_type_capture);
	if (A.have_cap_id) cc.capture.pDeviceID = &A.cap_id;
	cc.sampleRate       = SR;
	cc.capture.format   = ma_format_s16;  cc.capture.channels = CH;
	cc.periodSizeInFrames = 480;
	cc.dataCallback     = cap_cb;
	if (ma_device_init(&A.ctx, &cc, &A.cap_dev) != MA_SUCCESS) {
		fprintf(stderr, "[milna] capture device init FAILED\n");
		return -3;
	}

	ma_device_config pc = ma_device_config_init(ma_device_type_playback);
	if (A.have_play_id) pc.playback.pDeviceID = &A.play_id;
	pc.sampleRate       = SR;
	pc.playback.format  = ma_format_s16;  pc.playback.channels = CH;
	pc.periodSizeInFrames = 480;
	pc.dataCallback     = play_cb;
	if (ma_device_init(&A.ctx, &pc, &A.play_dev) != MA_SUCCESS) {
		ma_device_uninit(&A.cap_dev); return -3;
	}

	if (ma_device_start(&A.cap_dev)  != MA_SUCCESS) return -4;
	if (ma_device_start(&A.play_dev) != MA_SUCCESS) return -4;
	A.started = 1;
	return 0;
}

/* incoming screenshare/system audio (wire type 4): decode stereo music and
 * mix into playback. separate decoders from voice; downmix to mono into the
 * existing mono mix ring (the mixer is mono). */
void audio_share_recv(int slot, const uint8_t *opus, int len) {
	if (slot < 0 || slot >= 16) return;
	if (!share_dec[slot]) {
		int err;
		share_dec[slot] = opus_decoder_create(SR, 1, &err);
		if (err != OPUS_OK) { share_dec[slot] = NULL; return; }
	}
	int16_t mono[FRAME];
	int n = opus_decode(share_dec[slot], opus, len, mono, FRAME, 0);
	if (n <= 0) return;
	{
		static int rcvd;
		if (rcvd == 0)
			fprintf(stderr, "[milna] share audio: first frame RECEIVED "
			        "from slot %d (%d samples)\n", slot, n);
		if ((++rcvd % 500) == 0)
			fprintf(stderr, "[milna] share audio: received %d frames\n", rcvd);
	}
	/* mix into a SEPARATE slot (slot+16) so screenshare audio never shares
	 * a write cursor with the sender's voice (that collision = static). */
	mix_add(slot + 16, mono, (size_t)n);
}

void audio_recv_packet(int slot, int seq, const uint8_t *opus, int len) {
	if (slot < 0 || slot >= 16) return;
	/* pending reset from an undeafen: clear this slot's jitter + decoder
	 * here on the udp thread so we never reset a decoder mid-use. */
	if (atomic_exchange_explicit(&A.reset_slot[slot], 0, memory_order_relaxed)) {
		J.lead[slot] = 0; J.minsl[slot] = 0; J.cnt[slot] = 0;
		A.wcur[slot] = 0; A.have_seq[slot] = 0;
		if (A.dec[slot]) opus_decoder_ctl(A.dec[slot], OPUS_RESET_STATE);
	}
	if (!A.dec[slot]) {
		int err;
		A.dec[slot] = opus_decoder_create(SR, CH, &err);
		if (err != OPUS_OK) { A.dec[slot] = NULL; return; }
	}
	enum { MAXDEC = 5760 };           /* 120ms @ 48k, opus maximum */
	static int16_t pcm[MAXDEC];       /* udp thread only */

	if (A.have_seq[slot] && seq >= 0) {
		int gap = seq - A.expect_seq[slot];
		if (gap >= 2 && gap <= 5) {
			for (int g = 0; g < gap - 1; g++) {
				int cn = opus_decode(A.dec[slot], NULL, 0, pcm, FRAME, 0);
				if (cn > 0) mix_add(slot, pcm, (size_t)cn);
			}
		}
		if (gap == 1 || (gap >= 2 && gap <= 5)) {
			int fn = opus_decode(A.dec[slot], opus, len, pcm, MAXDEC, 1);
			if (fn > 0) mix_add(slot, pcm, (size_t)fn);
		}
	}

	int n = opus_decode(A.dec[slot], opus, len, pcm, MAXDEC, 0);
	if (n <= 0) return;
	A.expect_seq[slot] = seq + 1;
	A.have_seq[slot] = 1;
	mix_add(slot, pcm, (size_t)n);
}

void audio_set_muted(int m) { atomic_store_explicit(&A.muted, m, memory_order_relaxed); }

void audio_set_deafened(int d) {
	int was = atomic_load_explicit(&A.deafened, memory_order_relaxed);
	atomic_store_explicit(&A.deafened, d, memory_order_relaxed);
	if (was && !d)
		for (int s = 0; s < 16; s++)
			atomic_store_explicit(&A.reset_slot[s], 1, memory_order_relaxed);
}

void audio_set_gain(int slot, int percent) {
	if (slot < 0 || slot >= 16) return;
	if (percent < 0) percent = 0;
	if (percent > 200) percent = 200;
	A.gain_init[slot] = 1;
	atomic_store_explicit(&A.gain[slot], percent, memory_order_relaxed);
}
int audio_get_gain(int slot) {
	if (slot < 0 || slot >= 16) return 100;
	return A.gain_init[slot] ? atomic_load_explicit(&A.gain[slot],
	                              memory_order_relaxed) : 100;
}

void audio_stop(void) {
	if (!A.started) return;
	A.started = 0;
	ma_device_uninit(&A.cap_dev);
	ma_device_uninit(&A.play_dev);
	if (A.enc) opus_encoder_destroy(A.enc);
	A.enc = NULL;
	for (int i = 0; i < 16; i++)
		if (A.dec[i]) { opus_decoder_destroy(A.dec[i]); A.dec[i] = NULL; }
	aproc_free();
}
