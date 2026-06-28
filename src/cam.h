#ifndef CAM_H
#define CAM_H
int  cam_start(void);    /* 0 ok; may prompt for camera permission */
void cam_stop(void);
int  cam_active(void);
#endif
