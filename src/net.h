#ifndef NET_H
#define NET_H
#include <stdint.h>

/* server: "host" or "host:port" (old ws:// urls tolerated). 0 on success. */
int  net_join(const char *server, const char *room, const char *name);
void net_leave(void);

int  net_self_slot(void);   /* my media slot, -1 before joined */
int  net_peers(int slots[], char names[][32], int max);

int  net_send_video(const uint8_t *frame, int len, int is_key, int is_screen,
                    int layer);
/* complete received frames, per sender slot + source (network thread!) */
typedef void (*net_video_fn)(int slot, const uint8_t *frame, int len,
                             int is_key, int is_screen, void *user);
void net_set_video_handler(net_video_fn fn, void *user);
int  net_keyframe_wanted(void);

void net_want_high(int hi);   /* request high-quality video layer */
int  net_peer_state(int slot);          /* bit0=muted bit1=deafened */
void net_announce_state(int muted, int deaf);
#endif
