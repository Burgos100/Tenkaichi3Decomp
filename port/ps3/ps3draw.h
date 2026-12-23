/* The thread that draws (ps3draw.c), for gs_core.c, which gives it a display list at a time. */
#ifndef PS3DRAW_H
#define PS3DRAW_H

int Port_DrawStart(void (*list)(void)); /* 0: there is no thread, the caller draws itself */
void Port_DrawPost(void);               /* the next list is ready: `list` runs on the thread */
void Port_DrawWait(void);               /* returns when no list is being drawn */
int Port_DrawBusy(void);
int Port_OnDrawThread(void);

#endif
