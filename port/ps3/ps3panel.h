/* The panel of settings over the game, opened with L3 and R3 together (ps3panel.c). */
#ifndef PS3PANEL_H
#define PS3PANEL_H
extern int gPanelFps60; /* wanted: gs_rsx3d.c turns it on or off between two pictures, and says here if it cannot be */
extern int gPanelFxOff; /* the effects that are off, by the bits of the PC version's fx_off (Port_FxOff) */
void Panel_Init(void);
void Panel_Pad(int socket, unsigned char *data);
void Panel_Picture(int pictures); /* a step has put so many on the screen */
void Panel_Draw(void (*rect)(float x0, float y0, float x1, float y1, unsigned rgba));
#endif
