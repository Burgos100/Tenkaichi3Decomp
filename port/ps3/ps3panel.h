/* The panel of settings over the game, opened with L3 and R3 together (ps3panel.c). */
#ifndef PS3PANEL_H
#define PS3PANEL_H
#include <stdint.h>
extern int gPanelFps60; /* wanted: gs_rsx3d.c turns it on or off between two pictures, and says here if it cannot be */
extern int gPanelPhoto; /* the next picture goes to a file */
extern int gPanelFxOff; /* the effects that are off, by the bits of the PC version's fx_off (Port_FxOff) */
void Panel_Init(void);
void Panel_Pad(int socket, unsigned char *data);
void Panel_Picture(int pictures); /* a step has put so many on the screen */
enum { PANEL_W = 512, PANEL_H = 128 }; /* its texture, white with an alpha */
void Panel_Texture(uint32_t *argb);
/* In pixels of a screen of 1280 x 720, and in texels from u, v on. */
typedef void PanelQuad(int x, int y, int w, int h, int u, int v, int tw, int th, unsigned rgba);
void Panel_Draw(PanelQuad *quad);
#endif
