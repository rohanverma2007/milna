#ifndef VID_H
#define VID_H
#include <stdint.h>

#define VID_MAX_W 3840
#define VID_MAX_H 2160

typedef struct vid_enc vid_enc;
typedef struct vid_dec vid_dec;

vid_enc *vid_enc_new(int w, int h, int fps, int kbps);
int  vid_enc_frame(vid_enc *e, const uint8_t *bgra, int force_key,
                   uint8_t *out, int cap, int *is_key);
void vid_enc_del(vid_enc *e);

vid_dec *vid_dec_new(void);
int  vid_dec_frame(vid_dec *d, const uint8_t *data, int len,
                   uint8_t *out, int out_cap, int *w, int *h);
void vid_dec_del(vid_dec *d);

#endif
