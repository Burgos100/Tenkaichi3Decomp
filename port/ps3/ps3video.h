#ifndef BT3_PS3_VIDEO_H
#define BT3_PS3_VIDEO_H

#include <stdint.h>

int Port_Ps3VideoInit(void);
void Port_Ps3VideoPresent(const uint32_t *xrgb, uint32_t width, uint32_t height);
void Port_Ps3VideoPoll(void);

#endif
