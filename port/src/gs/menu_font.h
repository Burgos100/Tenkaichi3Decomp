/* The port's pre-cut menu lettering (bt3_menu_font.bin, made by port/tools/make_menu_font.py).
 *
 * The Options rows used to cut their letters out of the disc's label pictures every time the screen opened, which
 * made it pause for seconds.  The same letters are now cut once, off-line, into a small file under
 * game-text/assets; this module reads it and puts a label together exactly as namefont.c did. */
#ifndef PORT_MENU_FONT_H
#define PORT_MENU_FONT_H

#ifdef __cplusplus
extern "C" {
#endif

enum { MF_NORMAL, MF_SELECTED };

/* 1 when the font file was read. */
int MenuFont_Ready(void);
/* A label as straight RGBA, 512 x 32 (malloc'd; the caller frees).  NULL: not ready, a character the file has no
   letter for, or a label that would not fit the 512-pixel row. */
unsigned char *MenuFont_Compose(int style, const char *text, int *w, int *h);
/* Composes every label of `texts` in the normal and the selected style.  The arrays are filled with malloc'd
   pictures, or left NULL when the file cannot be read or any label cannot be made (then 0 is returned and nothing
   is left allocated). */
int MenuFont_ComposeTexts(const char *dataRoot, const char *const *texts, int count,
                          unsigned char **normal, unsigned char **selected);

#ifdef __cplusplus
}
#endif
#endif
