/*
 * The panel of settings over the game, as the PC version's window (port/src/gs/ui.cpp): L3 and R3 together open it and
 * close it, L1 and R1 go to the other tab, up and down choose, X or left and right change. It takes the pads while it is open; the game goes on (a fight can be paused before). What is changed is seen at
 * once, is saved when it closes, and starts a stretch of its own in the console's log.
 * Compiled with hard floats, as gs_rsx3d.c, which draws it.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/systime.h>
#include "ps3diag.h"
#include "ps3panel.h"
#include "ps3panel_font.h"
#include "ps3parts.h"

extern int Port_Setting(const char *name, int def);
extern void Port_SettingSave(const char *name, int value);
extern void Port_SettingsWrite(void);
extern void Port_Ps3VideoTimes(uint64_t *waitNs, uint64_t *rsxNs, uint32_t *pictures);
extern int gRsx3dHeight; /* gs_rsx3d.c */
extern uint32_t gRsx3dSize[2];

enum { ROW_FPS60, ROW_TALL, ROW_SMOOTH, ROW_METER, ROWS_VIDEO, ROWS_FX = 7, TABS = 2 };
static const char *const kTab[TABS] = {"Vídeo", "Efectos"};
static const int kRows[TABS] = {ROWS_VIDEO, ROWS_FX};
static const struct { const char *name, *tip; } kRow[TABS][ROWS_FX] = {
    {{"Movimiento suave", "Una imagen más entre cada dos. La pelea no cambia."},
     {"Resolución de la escena", "Más líneas se ven mejor y le cuestan más al chip."},
     {"Suavizar los bordes", "Quita los dientes de sierra de luchadores y escenario."},
     {"Mostrar las imágenes por segundo", "Abajo a la izquierda, también mientras juegas."}},
    /* the bits of fx_off, from 1 on */
    {{"Contorno", "La línea negra alrededor de los luchadores."},
     {"Tinte a través de objetos", "El color de un luchador detrás del escenario."},
     {"Tinte de la distancia", "La bruma que tiñe lo que está lejos."},
     {"Resplandor", "El brillo alrededor de lo muy claro y el del cielo."},
     {"Desenfoque lejano", "El escenario del fondo, menos nítido."},
     {"Desenfoque al moverse", "El del escenario cuando la vista gira o avanza rápido."},
     {"Neblina", "El polvo o la niebla que flota en algunos escenarios."}}};
static const int kTall[4] = {448, 576, 720, 0};
static const char *const kTallName[4] = {"448 líneas (la consola)", "576 líneas", "720 líneas", "Automática (448 a 720)"};

int gPanelFps60, gPanelFxOff, gPanelPhoto;
static int sMeter, sOpen, sTab, sRow;
static int sHeld[2]; /* what closed it is not for the game until it is let go */
static unsigned sFps, sRsxTenths;

/* gfxm_a.c, eft_c.c and gs_rsx3d.c ask */
int Port_FxOff(int bit) { return (gPanelFxOff & bit) != 0; }

void Panel_Init(void) {
    gPanelFps60 = Port_Setting("fps60", 0) != 0;
    gPanelFxOff = Port_Setting("fx_off", 0) & 255;
    sMeter = Port_Setting("meter", 0) != 0;
}

static int tall(void) {
    return gRsx3dHeight == 0 ? 3 : gRsx3dHeight < 576 ? 0 : gRsx3dHeight < 720 ? 1 : 2;
}

static int row_on(int row) {
    return sTab == 1 ? !(gPanelFxOff >> row & 1) : row == ROW_FPS60 ? gPanelFps60 : row == ROW_SMOOTH ? (gRsxOptions & RSX_SMOOTH) != 0 : sMeter;
}

static void set(const char *name, int value) {
    Port_SettingSave(name, value);
    Port_DiagPanel(name, value);
}

static void row_turn(int row, int step) {
    if (sTab == 1) {
        set("fx_off", gPanelFxOff ^= 1 << row);
        return;
    }
    switch (row) {
    case ROW_FPS60: set("fps60", gPanelFps60 = !gPanelFps60); break;
    case ROW_TALL: set("scene_height", gRsx3dHeight = kTall[(tall() + step) & 3]); break;
    case ROW_SMOOTH: gRsxOptions ^= RSX_SMOOTH; set("smooth_edges", row_on(row)); break;
    default: set("meter", sMeter = !sMeter); break;
    }
}

/* What a pad says (ps3pad.c's frame), before the game has it. */
void Panel_Pad(int socket, unsigned char *data) {
    enum { LEFT = 0x8000, DOWN = 0x4000, RIGHT = 0x2000, UP = 0x1000, BOTH = 0x0600, SHOULDERS = 0x0C, CROSS = 0x40, CIRCLE = 0x20, TRIANGLE = 0x10 };
    static unsigned before[2];
    unsigned now = (unsigned)(data[0] << 8 | data[1]) ^ 0xFFFF, was = before[socket], hit = now & ~was;

    before[socket] = now;
    if (((now & BOTH) == BOTH && (was & BOTH) != BOTH) || (sOpen && (hit & CIRCLE))) {
        sOpen = !sOpen;
        sHeld[0] = sHeld[1] = 1;
        if (!sOpen) {
            Port_SettingsWrite();
        }
    } else if (sOpen) {
        gPanelPhoto |= (hit & TRIANGLE) != 0;
        if (hit & SHOULDERS) {
            sTab = !sTab;
            sRow = 0;
        }
        sRow = (sRow + ((hit & DOWN) != 0) + ((hit & UP) != 0) * (kRows[sTab] - 1)) % kRows[sTab];
        if (hit & (CROSS | LEFT | RIGHT)) {
            row_turn(sRow, hit & LEFT ? -1 : 1);
        }
    }
    if (sOpen || (sHeld[socket] && now != 0)) {
        memset(data, 0, 18);
        data[0] = data[1] = 0xFF;
        data[2] = data[3] = data[4] = data[5] = 0x80;
    } else {
        sHeld[socket] = 0;
    }
}

void Panel_Picture(int pictures) {
    static uint64_t since, rsx;
    static uint32_t count;
    static unsigned shown;
    uint64_t now = sysGetSystemTime(), waitNs, rsxNs;
    uint32_t n;

    shown += (unsigned)pictures;
    if (now - since < 1000000u) {
        return;
    }
    Port_Ps3VideoTimes(&waitNs, &rsxNs, &n);
    sFps = (unsigned)((shown * 1000000ull + (now - since) / 2) / (now - since));
    sRsxTenths = n != count ? (unsigned)((rsxNs - rsx) / 100000u / (n - count)) : 0;
    since = now;
    rsx = rsxNs;
    count = n;
    shown = 0;
}

_Static_assert(sizeof(kFont) == PANEL_W * PANEL_H + 1, "make_panel_font.py");

void Panel_Texture(uint32_t *argb) {
    int i;

    for (i = 0; i < PANEL_W * PANEL_H; i++) {
        unsigned a = (unsigned)(kFont[i] <= '9' ? kFont[i] - '0' : kFont[i] - 'A' + 10);
        argb[i] = a * 17u << 24 | 0xFFFFFFu;
    }
}

/* ui.cpp style(), and the rest of Dear ImGui's dark colours. */
#define COL_WINDOW 0x12141CF5u
#define COL_TITLE 0x1A1F2BFFu
#define COL_FRAME 0x262B3BFFu
#define COL_FRAME_AT 0x363D52FFu
#define COL_BUTTON 0x2B3345FFu
#define COL_ACCENT 0xF58C21FFu
#define COL_TAB 0x212633FFu
#define COL_TAB_AT 0xF58C21CCu
#define COL_LINE 0x6E6E8080u
#define COL_AT 0x4296FAFFu
#define COL_TEXT 0xFFFFFFFFu
#define COL_DIM 0x909090FFu
enum { FRAME = 32, STEP = 40, COMBO = 300, WIDTH = 620, LEFT_X = 80, TOP_Y = 122 };

static PanelQuad *sQuad;

static void fill(int x, int y, int w, int h, unsigned rgba) {
    sQuad(x, y, w, h, (WHITE >> 16) + 2, (WHITE & 0xFFFF) + 2, 0, 0, rgba);
}

static void image(int x, int y, int w, int h, int shape, unsigned rgba) {
    sQuad(x, y, w, h, shape >> 16, shape & 0xFFFF, w, h, rgba);
}

/* The corners of a circle of the radius r; round: 1 those above, 2 those below. */
static void box(int x, int y, int w, int h, int shape, int r, int round, unsigned rgba) {
    int i;

    for (i = 0; i < 4; i++) {
        int right = i & 1, low = i >> 1, cx = right ? x + w - r : x, cy = low ? y + h - r : y;
        if (round >> low & 1) {
            image(cx, cy, r, r, shape + (right * r << 16) + low * r, rgba);
        } else {
            fill(cx, cy, r, r, rgba);
        }
    }
    fill(x + r, y, w - 2 * r, r, rgba);
    fill(x + r, y + h - r, w - 2 * r, r, rgba);
    fill(x, y + r, w, h - 2 * r, rgba);
}

static void ring(int x, int y, int w, int h, unsigned rgba) {
    int i;

    for (i = 0; i < 4; i++) {
        int right = i & 1, low = i >> 1;
        image(right ? x + w - 8 : x, low ? y + h - 8 : y, 8, 8, RING8 + (right * 8 << 16) + low * 8, rgba);
    }
    for (i = 0; i < 2; i++) {
        fill(x + 8, i ? y + h - 2 : y, w - 16, 2, rgba);
        fill(i ? x + w - 2 : x, y + 8, 2, h - 16, rgba);
    }
}

/* UTF-8, those that make_panel_font.py has; the width. Without a colour it is only measured. */
static int text(int x, int y, const char *s, unsigned rgba) {
    int x0 = x;

    while (*s != '\0') {
        unsigned c = (unsigned char)*s++, i;
        if (c >= 0x80) {
            for (c &= c >= 0xE0 ? 0x0F : 0x1F; (*s & 0xC0) == 0x80; s++) {
                c = c << 6 | (*s & 0x3F);
            }
            for (i = 0; i < sizeof(kMore) / sizeof(kMore[0]) - 1 && kMore[i] != c; i++) {
            }
            c = 127 + i;
        }
        c -= 32;
        if (rgba != 0 && c != 0) {
            sQuad(x - 1, y, kGlyph[c].w + 3, FONT_LINE, kGlyph[c].x, kGlyph[c].y, kGlyph[c].w + 3, FONT_LINE, rgba);
        }
        x += kGlyph[c].w;
    }
    return x - x0;
}

static void row_draw(int row, int x, int y) {
    int at = row == sRow, combo = sTab == 0 && row <= ROW_TALL, w = combo ? COMBO : FRAME;

    box(x, y, w, FRAME, DISC6, 6, 3, at ? COL_FRAME_AT : COL_FRAME);
    if (combo) {
        box(x + w - FRAME, y, FRAME, FRAME, DISC6, 6, 3, COL_BUTTON);
        image(x + w - 22, y + 13, 12, 8, ARROW, COL_TEXT);
        text(x + 10, y + 3, row == ROW_TALL ? kTallName[tall()] : gPanelFps60 ? "60 imágenes por segundo" : "No (30, como la consola)", COL_TEXT);
    } else if (row_on(row)) {
        image(x + 6, y + 6, 20, 20, CHECK, COL_ACCENT);
    }
    if (at) {
        ring(x - 4, y - 4, w + 8, FRAME + 8, COL_AT);
    }
    text(x + w + 12, y + 3, kRow[sTab][row].name, COL_TEXT);
}

void Panel_Draw(PanelQuad *quad) {
    const int height = 36 + 14 + 40 + ROWS_FX * STEP + 2 * FONT_LINE + 30, x = LEFT_X + 18;
    char meter[64];
    int i, w, tx = x, y = TOP_Y;

    sQuad = quad;
    snprintf(meter, sizeof(meter), "%u fps   chip %u.%u ms   %u líneas", sFps, sRsxTenths / 10, sRsxTenths % 10, (unsigned)gRsx3dSize[1]);
    if (!sOpen) {
        if (sMeter) {
            box(LEFT_X, 630, text(0, 0, meter, 0) + 24, 36, DISC10, 10, 3, 0x12141C99u);
            text(LEFT_X + 12, 635, meter, COL_TEXT);
        }
        return;
    }
    box(LEFT_X, y, WIDTH, 36, DISC10, 10, 1, COL_TITLE);
    text(LEFT_X + (WIDTH - text(0, 0, "Ajustes", 0)) / 2, y + 5, "Ajustes", COL_TEXT);
    y += 36;
    box(LEFT_X, y, WIDTH, height - 36, DISC10, 10, 2, COL_WINDOW);
    y += 14;
    for (i = 0; i < TABS; i++) {
        w = text(0, 0, kTab[i], 0) + 24;
        box(tx, y, w, FRAME, DISC6, 6, 1, i == sTab ? COL_TAB_AT : COL_TAB);
        text(tx + 12, y + 3, kTab[i], COL_TEXT);
        tx += w + 6;
    }
    fill(x, y + FRAME, WIDTH - 36, 2, COL_TAB_AT);
    y += FRAME + 14;
    for (i = 0; i < kRows[sTab]; i++) {
        row_draw(i, x, y + i * STEP);
    }
    if (sTab == 0) {
        text(x, y + ROWS_VIDEO * STEP + 8, "Ahora:", COL_TEXT);
        text(x + 66, y + ROWS_VIDEO * STEP + 8, meter, COL_TEXT);
    }
    y += ROWS_FX * STEP;
    text(x, y, kRow[sTab][sRow].tip, COL_DIM);
    fill(x, y + FONT_LINE + 6, WIDTH - 36, 1, COL_LINE);
    text(x, y + FONT_LINE + 13, "✕: cambiar   ○: cerrar   △: foto   L1 / R1: pestaña", COL_DIM);
}
