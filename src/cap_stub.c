/* linux doesnt have compatability for screensharing yet, stub is left */
#include "cap.h"
int  cap_start(void) { return -1; }
void cap_stop(void) {}
int  cap_active(void) { return 0; }
