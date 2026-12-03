/* The port's option rows and value captions, made from the game's own label sheets (option_labels.c).
 *
 * The game's Options movie names its text by picture: rows use the label sheets of section 16 (images 3 and 7),
 * the two-way picker uses section 14 (images 11 and 14), the bottom bar uses section 27 (images 8 and 9).  A
 * generated label is written into a spare row of a copy of one of those sheets, and the clips are pointed at it
 * by entry index and texture rectangle.  Nothing here uses an ASCII font. */
#ifndef PORT_OPTION_LABELS_H
#define PORT_OPTION_LABELS_H

#ifdef __cplusplus
extern "C" {
#endif

/* Builds every label of the JSON tree, writes the generated sheets and repoints gOption->tex[3]/[7]/[11]/[14]/
   [8]/[9] at the shadow entry tables.  Call after Option_Init has loaded gOption and created the movie.
   Labels stay valid until OptionLabels_Term.  1: the rows can be drawn. */
int OptionLabels_Build(void);
void OptionLabels_Term(void);

/* MenuJsonItem.label -> generated row label: texture entry index for both the off and the on clip, and the
   512 x 32 row (0..7) in that sheet.  0: this label has no row picture. */
int OptionLabels_Row(int label, int *tex, int *row);

/* MenuJsonItem.valueLabel[i] -> generated picker caption: entry index and row (0..7) in the 256 x 256 sheet. */
int OptionLabels_Value(int label, int *tex, int *row);

/* The "Back" label of the port pages: entry index and row (0) in the 256 x 64 bottom sheet. */
int OptionLabels_Back(int *tex, int *row);

#ifdef __cplusplus
}
#endif
#endif
