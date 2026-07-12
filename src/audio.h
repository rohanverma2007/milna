#ifndef AUDIO_H
#define AUDIO_H
#include <stddef.h>
#include <stdint.h>

typedef void (*audio_sink_fn)(const uint8_t *opus, int len, void *user);

int  audio_start(audio_sink_fn sink, void *user);
void audio_stop(void);

void audio_recv_packet(int slot, int seq, const uint8_t *opus, int len);
void audio_reset_slot(int slot);

int  audio_share_start(void);
void audio_share_stop(void);
void audio_share_feed(const int16_t *stereo, int frames);
void audio_share_recv(int slot, int seq, const uint8_t *opus, int len);
void audio_share_set_sink(audio_sink_fn fn);
void audio_share_set_gain(int slot, int pct);
int  audio_share_get_gain(int slot);

void audio_set_muted(int muted);
void audio_set_deafened(int deaf);

void audio_set_gain(int slot, int percent);
int  audio_get_gain(int slot);

int  audio_list(int capture, char names[][64], int max);
int  audio_select(int capture, int idx);
int  audio_select_by_name(int capture, const char *name);
const char *audio_sel_name(int capture);

#endif
