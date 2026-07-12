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
#define FRAME     480
#define MAX_PKT   4000
#define RING_SAMP (FRAME * 64)

static struct {
	ma_device cap_dev;
	ma_device play_dev;
	OpusEncoder *enc;
	OpusDecoder *dec[16];

	int expect_seq[16], have_seq[16];
	audio_sink_fn sink;
	audio_sink_fn share_sink;
	void *user;
	atomic_int muted;
	atomic_int deafened;
	atomic_int reset_slot[32];

	atomic_int gain[32];
	int gain_init[32];

	_Atomic int mix[RING_SAMP];
	atomic_size_t r;
	size_t wcur[32];

	ma_context ctx;
	int ctx_up;
	ma_device_id cap_id, play_id;
	int have_cap_id, have_play_id;
	char cap_name[64], play_name[64];

	int16_t cap[FRAME];
	int cap_n;

	atomic_int started;
} A;

enum {
	JB_MIN = FRAME * 4,
	JB_DEF = FRAME * 7,
	JB_MAX = FRAME * 20,
	JB_SHRINK_MARGIN = 5,
	JB_WIN = 750,
	JB_MAXAHEAD = JB_MAX + FRAME * 5
};

static struct {
	size_t lead[32];
	long minsl[32];
	int cnt[32];
	int repos[32];
	int shrink[32];
	int drain[32];
} J;

static void mix_add(int slot, const int16_t *pcm, size_t n) {
	size_t r = atomic_load_explicit(&A.r, memory_order_acquire);
	size_t w = A.wcur[slot];
	int fresh = 0;
	if (J.lead[slot] == 0) {
		J.lead[slot] = JB_DEF;
		J.minsl[slot] = (long)RING_SAMP;
		fresh = 1;
	}

	long slack = (long)(w - r);

	if (!fresh) {
		if (J.drain[slot]) {
			if (slack > (long)J.lead[slot]) return;
			J.drain[slot] = 0;
		} else if (slack > JB_MAXAHEAD) {
			J.drain[slot] = 1;
			J.repos[slot]++;
			return;
		}
	}

	int reposition = fresh || slack < (long)(FRAME * 2);
	if (reposition) {
		if (!fresh && J.lead[slot] < (size_t)JB_MAX) {
			J.lead[slot] += FRAME;
			J.repos[slot]++;
		}
		w = r + J.lead[slot];
		slack = (long)J.lead[slot];
		J.minsl[slot] = (long)RING_SAMP; J.cnt[slot] = 0;
		J.shrink[slot] = 0;
	}

	if (slack < J.minsl[slot]) J.minsl[slot] = slack;
	if (++J.cnt[slot] >= JB_WIN) {
		J.cnt[slot] = 0;
		if (J.minsl[slot] > (long)(J.lead[slot] + JB_SHRINK_MARGIN * FRAME) &&
			J.lead[slot] > (size_t)JB_MIN)
			J.shrink[slot] = 1;
		J.minsl[slot] = (long)RING_SAMP;
	}

	if (J.shrink[slot] && J.lead[slot] > (size_t)JB_MIN) {
		int quiet = 1;
		for (size_t i = 0; i < n; i++)
			if (pcm[i] > 300 || pcm[i] < -300) { quiet = 0; break; }
		if (quiet) {
			J.shrink[slot] = 0;
			J.lead[slot] -= FRAME;
			return;
		}
	}

	int g = atomic_load_explicit(&A.gain[slot], memory_order_relaxed);
	if (g == 0 && !A.gain_init[slot]) g = 100;
	for (size_t i = 0; i < n; i++) {
		int v = pcm[i] * g / 100;
		atomic_fetch_add_explicit(&A.mix[(w + i) % RING_SAMP], v,
			memory_order_relaxed);
	}
	A.wcur[slot] = w + n;
}

static void mix_read(int16_t *dst, size_t n) {
	size_t r = atomic_load_explicit(&A.r, memory_order_relaxed);
	for (size_t i = 0; i < n; i++) {
		int v = atomic_exchange_explicit(&A.mix[(r + i) % RING_SAMP], 0,
			memory_order_relaxed);
		dst[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
	}
	atomic_store_explicit(&A.r, r + n, memory_order_release);
}

static void on_frame(int16_t *pcm) {
	aproc_capture(pcm);
	if (atomic_load_explicit(&A.muted, memory_order_relaxed)) return;
	uint8_t pkt[MAX_PKT];
	int n = opus_encode(A.enc, pcm, FRAME, pkt, sizeof(pkt));
	if (n > 0 && A.sink) A.sink(pkt, n, A.user);
}

static OpusEncoder *share_enc;
static OpusDecoder *share_dec[16];
static int share_expect_seq[16], share_have_seq[16];
static _Atomic int share_audio_on;

int audio_share_start(void) {
	if (!share_enc) {
		int err;
		share_enc = opus_encoder_create(SR, 1, OPUS_APPLICATION_AUDIO, &err);
		if (err != OPUS_OK) { share_enc = NULL; return -1; }
		opus_encoder_ctl(share_enc, OPUS_SET_BITRATE(32000));
		opus_encoder_ctl(share_enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_MUSIC));
		opus_encoder_ctl(share_enc, OPUS_SET_INBAND_FEC(1));
		opus_encoder_ctl(share_enc, OPUS_SET_PACKET_LOSS_PERC(10));
		fprintf(stderr, "[milna] share audio: encoder up (mono 32k music)\n");
	} else {
		opus_encoder_ctl(share_enc, OPUS_RESET_STATE);
	}
	atomic_store(&share_audio_on, 1);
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
}

void audio_share_feed(const int16_t *stereo, int frames) {
	if (!atomic_load_explicit(&share_audio_on, memory_order_relaxed)) return;
	if (!share_enc || frames != FRAME) return;

	int16_t mono[FRAME];
	for (int i = 0; i < FRAME; i++)
		mono[i] = (int16_t)(((int)stereo[2*i] + stereo[2*i+1]) / 2);
	uint8_t pkt[MAX_PKT];
	int n = opus_encode(share_enc, mono, FRAME, pkt, sizeof(pkt));
	if (n > 0 && A.share_sink) A.share_sink(pkt, n, A.user);
}

static void cap_cb(ma_device *d, void *out, const void *in, ma_uint32 nframes) {
	(void)d; (void)out;
	const int16_t *mic = (const int16_t *)in;
	for (ma_uint32 i = 0; i < nframes; i++) {
		A.cap[A.cap_n++] = mic ? mic[i] : 0;
		if (A.cap_n == FRAME) { on_frame(A.cap); A.cap_n = 0; }
	}
}
static int16_t play_ref[APROC_FRAME];
static int play_ref_n;

static void play_cb(ma_device *d, void *out, const void *in, ma_uint32 nframes) {
	(void)d; (void)in;
	int16_t *spk = (int16_t *)out;
	mix_read(spk, nframes);

	if (atomic_load_explicit(&A.deafened, memory_order_relaxed))
		memset(spk, 0, (size_t)nframes * sizeof(int16_t));

	for (ma_uint32 i = 0; i < nframes; i++) {
		play_ref[play_ref_n++] = spk[i];
		if (play_ref_n == APROC_FRAME) { aproc_playback(play_ref); play_ref_n = 0; }
	}
}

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
	if (atomic_load_explicit(&A.started, memory_order_relaxed)) {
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
	return -1;
}

const char *audio_sel_name(int capture) {
	return capture ? A.cap_name : A.play_name;
}

int audio_start(audio_sink_fn sink, void *user) {
	int err;
	memset(&A.cap, 0, sizeof(A.cap));
	memset(play_ref, 0, sizeof(play_ref)); play_ref_n = 0;
	A.sink = sink; A.user = user; A.cap_n = 0;
	atomic_store(&A.muted, 0);

	A.enc = opus_encoder_create(SR, CH, OPUS_APPLICATION_VOIP, &err);
	if (err != OPUS_OK) return -1;
	opus_encoder_ctl(A.enc, OPUS_SET_BITRATE(32000));
	opus_encoder_ctl(A.enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
	opus_encoder_ctl(A.enc, OPUS_SET_INBAND_FEC(1));
	opus_encoder_ctl(A.enc, OPUS_SET_PACKET_LOSS_PERC(15));

	opus_encoder_ctl(A.enc, OPUS_SET_DTX(0));
	if (aproc_init() != 0) return -5;
	atomic_store(&A.r, 0);
	for (int i = 0; i < RING_SAMP; i++) atomic_store(&A.mix[i], 0);
	memset(A.wcur, 0, sizeof(A.wcur));
	memset(&J, 0, sizeof(J));
	for (int i = 0; i < 32; i++) { A.gain[i] = 100; A.gain_init[i] = 1; }

	for (int i = 0; i < 32; i++)
		atomic_store_explicit(&A.reset_slot[i], 1, memory_order_relaxed);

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
	atomic_store_explicit(&A.started, 1, memory_order_release);
	return 0;
}

#define MAXDEC 5760

static int recv_decode(OpusDecoder **dp, int mixslot, int *have, int *expect,
		int seq, const uint8_t *opus, int len, int16_t *pcm, int maxdec) {
	if (atomic_exchange_explicit(&A.reset_slot[mixslot], 0, memory_order_relaxed)) {
		J.lead[mixslot] = 0; J.minsl[mixslot] = 0; J.cnt[mixslot] = 0;
		J.shrink[mixslot] = 0; J.drain[mixslot] = 0;
		A.wcur[mixslot] = 0; *have = 0;
		if (*dp) opus_decoder_ctl(*dp, OPUS_RESET_STATE);
	}
	if (!*dp) {
		int err;
		*dp = opus_decoder_create(SR, 1, &err);
		if (err != OPUS_OK) { *dp = NULL; return 0; }
	}
	if (*have && seq >= 0) {
		int gap = seq - *expect;
		if (gap >= 2 && gap <= 5) {
			for (int g = 0; g < gap - 1; g++) {
				int cn = opus_decode(*dp, NULL, 0, pcm, FRAME, 0);
				if (cn > 0) mix_add(mixslot, pcm, (size_t)cn);
			}
		}
		if (gap == 1 || (gap >= 2 && gap <= 5)) {
			int fn = opus_decode(*dp, opus, len, pcm, maxdec, 1);
			if (fn > 0) mix_add(mixslot, pcm, (size_t)fn);
		}
	}
	int n = opus_decode(*dp, opus, len, pcm, maxdec, 0);
	if (n <= 0) return 0;
	*expect = seq + 1;
	*have = 1;
	mix_add(mixslot, pcm, (size_t)n);
	return n;
}

void audio_share_recv(int slot, int seq, const uint8_t *opus, int len) {
	int16_t mono[FRAME];
	if (slot < 0 || slot >= 16) return;
	if (!atomic_load_explicit(&A.started, memory_order_acquire)) return;
	int n = recv_decode(&share_dec[slot], slot + 16, &share_have_seq[slot],
		&share_expect_seq[slot], seq, opus, len, mono, FRAME);
	if (n > 0) {
		static int rcvd;
		if (!rcvd++)
			fprintf(stderr, "[milna] share audio: first frame RECEIVED "
				"from slot %d (%d samples)\n", slot, n);
	}
}

void audio_recv_packet(int slot, int seq, const uint8_t *opus, int len) {
	static int16_t pcm[MAXDEC];
	if (slot < 0 || slot >= 16) return;
	if (!atomic_load_explicit(&A.started, memory_order_acquire)) return;
	recv_decode(&A.dec[slot], slot, &A.have_seq[slot], &A.expect_seq[slot],
		seq, opus, len, pcm, MAXDEC);
}

void audio_set_muted(int m) { atomic_store_explicit(&A.muted, m, memory_order_relaxed); }

void audio_reset_slot(int slot) {
	if (slot < 0 || slot >= 16) return;
	atomic_store_explicit(&A.reset_slot[slot], 1, memory_order_relaxed);
	atomic_store_explicit(&A.reset_slot[slot + 16], 1, memory_order_relaxed);
}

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
	if (!atomic_exchange_explicit(&A.started, 0, memory_order_acq_rel)) return;
	ma_device_uninit(&A.cap_dev);
	ma_device_uninit(&A.play_dev);
	if (A.enc) opus_encoder_destroy(A.enc);
	A.enc = NULL;

	aproc_free();
}
