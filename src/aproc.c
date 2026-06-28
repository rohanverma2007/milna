#include <speex/speex_echo.h>
#include <speex/speex_preprocess.h>
#include <stdio.h>
#include <stdatomic.h>
#include <string.h>
#include <stdlib.h>
#include "aproc.h"

#define SR 48000
#define TAIL (SR / 10) 
#define REF_RING (APROC_FRAME * 32)

static struct {
	SpeexEchoState *echo;
	SpeexPreprocessState *pre;
	int16_t ring[REF_RING];
	atomic_size_t w, r;
} P;

static size_t ref_avail(void) {
	return atomic_load_explicit(&P.w, memory_order_acquire)
	     - atomic_load_explicit(&P.r, memory_order_relaxed);
}
static void ref_write(const int16_t *src, size_t n) {
	size_t w = atomic_load_explicit(&P.w, memory_order_relaxed);
	size_t r = atomic_load_explicit(&P.r, memory_order_acquire);
	if (REF_RING - (w - r) < n) return;          /* full: drop, silently */
	for (size_t i = 0; i < n; i++) P.ring[(w + i) % REF_RING] = src[i];
	atomic_store_explicit(&P.w, w + n, memory_order_release);
}
static size_t ref_read(int16_t *dst, size_t n) {
	size_t have = ref_avail(); if (n > have) n = have;
	size_t r = atomic_load_explicit(&P.r, memory_order_relaxed);
	for (size_t i = 0; i < n; i++) dst[i] = P.ring[(r + i) % REF_RING];
	atomic_store_explicit(&P.r, r + n, memory_order_release);
	return n;
}

int aproc_init(void) {
	atomic_store(&P.w, 0); atomic_store(&P.r, 0);
	P.echo = speex_echo_state_init(APROC_FRAME, TAIL);
	if (!P.echo) return -1;
	int sr = SR;
	speex_echo_ctl(P.echo, SPEEX_ECHO_SET_SAMPLING_RATE, &sr);

	P.pre = speex_preprocess_state_init(APROC_FRAME, SR);
	if (!P.pre) return -2;
	speex_preprocess_ctl(P.pre, SPEEX_PREPROCESS_SET_ECHO_STATE, P.echo);

	int on = 1, off = 0;
	float agc_target = 8000.0f;       
	int   agc_max_gain = 20;
	int   agc_incr = 6, agc_decr = -10; 
	speex_preprocess_ctl(P.pre, SPEEX_PREPROCESS_SET_AGC, &on);
	speex_preprocess_ctl(P.pre, SPEEX_PREPROCESS_SET_AGC_LEVEL, &agc_target);
	speex_preprocess_ctl(P.pre, SPEEX_PREPROCESS_SET_AGC_MAX_GAIN, &agc_max_gain);
	speex_preprocess_ctl(P.pre, SPEEX_PREPROCESS_SET_AGC_INCREMENT, &agc_incr);
	speex_preprocess_ctl(P.pre, SPEEX_PREPROCESS_SET_AGC_DECREMENT, &agc_decr);

	int sup = -25, sup_active = -10;
	speex_preprocess_ctl(P.pre, SPEEX_PREPROCESS_SET_ECHO_SUPPRESS, &sup);
	speex_preprocess_ctl(P.pre, SPEEX_PREPROCESS_SET_ECHO_SUPPRESS_ACTIVE,
	                     &sup_active);
	speex_preprocess_ctl(P.pre, SPEEX_PREPROCESS_SET_DENOISE, &on);
	(void)off;
	return 0;
}

void aproc_capture(int16_t *pcm) {
	if (getenv("MILNA_NO_APROC")) return;

	int16_t ref[APROC_FRAME], clean[APROC_FRAME];
	size_t got = ref_read(ref, APROC_FRAME);
	if (got == APROC_FRAME) {
		speex_echo_cancellation(P.echo, pcm, ref, clean);
		memcpy(pcm, clean, sizeof(clean));
	}

	speex_preprocess_run(P.pre, pcm);
}

void aproc_playback(const int16_t *pcm) {
	if (getenv("MILNA_NO_APROC")) return;
	ref_write(pcm, APROC_FRAME);
}

void aproc_free(void) {
	if (P.echo) speex_echo_state_destroy(P.echo);
	if (P.pre)  speex_preprocess_state_destroy(P.pre);
	memset(&P, 0, sizeof(P));
}
