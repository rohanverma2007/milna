#ifndef MILNA_H
#define MILNA_H

#define MILNA_VERSION "1.9"
#include <stdint.h>

void ui_local_video(const uint8_t *bgra, int w, int h, int is_screen);
void streams_drop_slot(int slot);

#endif
