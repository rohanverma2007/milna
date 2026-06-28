#ifndef UPDATE_H
#define UPDATE_H
#include <stdint.h>
void        update_init(const char *local_version);  
void        update_check_async(void);   
void        update_run_blocking(void);  
int         update_ready(void);            
const char *update_latest_version(void);   
#endif
