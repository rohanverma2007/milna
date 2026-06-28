#ifndef MILNA_H
#define MILNA_H

#define MILNA_VERSION "1.7" 
#include <stdint.h>

typedef struct {
	uint32_t *px; 
	int w, h;
} fb;

enum { M_NONE, M_MOVE, M_DOWN, M_UP, M_TEXT, M_KEY_DOWN, M_KEY_UP };
typedef struct {
	int kind;
	int x, y;
	int btn;
	int key;
	char text[8];     
} in_event;

void ui_init(void);
void ui_input(const in_event *e);
void ui_frame(fb *f);
void ui_mark_dirty(void);

void ui_local_video(const uint8_t *bgra, int w, int h, int is_screen);
void streams_drop_slot(int slot);

int  milna_vbitrate(int base_kbps);
int  ui_needs_redraw(void);

void plat_invalidate(void);

#endif
