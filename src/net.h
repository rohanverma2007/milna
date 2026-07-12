#ifndef NET_H
#define NET_H
#include <stdint.h>

int  net_join(const char *server, const char *room, const char *name);
void net_leave(void);

int  net_self_slot(void);
int  net_peers(int slots[], char names[][32], int max);

int  net_send_video(const uint8_t *frame, int len, int is_key, int is_screen,
	int layer);

typedef void (*net_video_fn)(int slot, const uint8_t *frame, int len,
	int is_key, int is_screen, void *user);
void net_set_video_handler(net_video_fn fn, void *user);
int  net_keyframe_wanted(void);

int  net_peer_state(int slot);
void net_announce_state(int muted, int deaf);
#endif
