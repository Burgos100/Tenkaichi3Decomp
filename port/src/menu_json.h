/* bt3_menu.json: the port's settings tree, read at runtime from beside bt3_settings.txt.
 *
 * The tree is a list of rows on the game's Screen page ("screen"), each row either a picker
 * (a bt3_settings value with exactly two choices) or a submenu (its own rows, recursively).
 * Fixed pools: the file is small and a bad one must not fragment the game's heap.
 */
#ifndef PORT_MENU_JSON_H
#define PORT_MENU_JSON_H

#define MENU_JSON_MAX_ITEMS 128
#define MENU_JSON_MAX_CHILDREN 4
#define MENU_JSON_MAX_TITLE 16
#define MENU_JSON_MAX_DESC 96
#define MENU_JSON_MAX_SETTING 24
#define MENU_JSON_MAX_APPLY 16
#define MENU_JSON_MAX_VALUE 8

typedef struct MenuJsonValue {
    char text[MENU_JSON_MAX_VALUE];
    int value;
} MenuJsonValue;

typedef struct MenuJsonItem {
    char title[MENU_JSON_MAX_TITLE];
    char desc[MENU_JSON_MAX_DESC];
    char setting[MENU_JSON_MAX_SETTING];
    char apply[MENU_JSON_MAX_APPLY];
    int parent;                              /* -1: a row of the Screen page */
    int child[MENU_JSON_MAX_CHILDREN];
    int childCount;
    int valueCount;
    MenuJsonValue values[2];
    int label;                               /* option_labels.c: index of this title's picture */
    int valueLabel[2];                       /* option_labels.c: index of each value's picture */
} MenuJsonItem;

typedef struct MenuJsonTree {
    MenuJsonItem item[MENU_JSON_MAX_ITEMS];
    int count;
    int root[MENU_JSON_MAX_CHILDREN];
    int rootCount;
    int loaded;
} MenuJsonTree;

/* Loads bt3_menu.json beside bt3_settings.txt, or the embedded default. Cached for the run. 1: a tree is ready. */
int MenuJson_Load(void);
const MenuJsonTree *MenuJson_Get(void);
MenuJsonTree *MenuJson_Mutable(void);
const char *MenuJson_Path(void);             /* the file tried (empty when the embedded default is used) */
void MenuJson_Forget(void);                  /* tests only: forget what was loaded */

#endif
