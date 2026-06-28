#ifndef APROC_H
#define APROC_H
#include <stdint.h>

#define APROC_FRAME 480   /* 10ms @ 48k — process in these units */

int  aproc_init(void);
void aproc_free(void);

void aproc_capture(int16_t *pcm480);

void aproc_playback(const int16_t *pcm480);

#endif
