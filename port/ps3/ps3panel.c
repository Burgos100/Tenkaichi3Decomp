/*
 * The panel of settings over the game: L3 and R3 together open it and close it, up and down choose, X or left and right
 * change. It takes the pads while it is open; the game goes on (a fight can be paused before). What is changed is seen at
 * once, is saved when it closes, and starts a stretch of its own in the console's log.
 * Compiled with hard floats, as gs_rsx3d.c, which draws it.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/systime.h>
#include "ps3diag.h"
#include "ps3panel.h"
#include "ps3parts.h"

extern int Port_Setting(const char *name, int def);
extern void Port_SettingSave(const char *name, int value);
extern void Port_SettingsWrite(void);
extern void Port_Ps3VideoTimes(uint64_t *waitNs, uint64_t *rsxNs, uint32_t *pictures);
extern int gRsx3dHeight; /* gs_rsx3d.c */
extern uint32_t gRsx3dSize[2];

enum { ROW_FPS60, ROW_TALL, ROW_SMOOTH, ROW_GLOW, ROW_FAR, ROW_MOVE, ROW_HAZE, ROW_METER, ROWS };
static const struct { const char *name; int fx; } kRow[ROWS] = {
    {"60 FPS", 0}, {"LINEAS DE LA ESCENA", 0}, {"SUAVIZAR BORDES", 0}, {"RESPLANDOR", 8}, {"DESENFOQUE LEJANO", 16},
    {"DESENFOQUE AL MOVERSE", 32}, {"NEBLINA DEL ESCENARIO", 64}, {"MEDIDOR EN PANTALLA", 0}};

int gPanelFps60, gPanelFxOff;
static int sMeter, sOpen, sRow;
static int sHeld[2]; /* what closed it is not for the game until it is let go */
static unsigned sFps, sRsxTenths;

/* gfxm_a.c, eft_c.c and gs_rsx3d.c ask */
int Port_FxOff(int bit) { return (gPanelFxOff & bit) != 0; }

void Panel_Init(void) {
    gPanelFps60 = Port_Setting("fps60", 0) != 0;
    gPanelFxOff = Port_Setting("fx_off", 0) & 255;
    sMeter = Port_Setting("meter", 0) != 0;
}

static int row_on(int row) {
    return row == ROW_FPS60 ? gPanelFps60 : row == ROW_TALL ? gRsx3dHeight : row == ROW_SMOOTH ? (gRsxOptions & RSX_SMOOTH) != 0 :
           row == ROW_METER ? sMeter : !(gPanelFxOff & kRow[row].fx);
}

static void row_turn(int row) {
    switch (row) {
    case ROW_FPS60: Port_SettingSave("fps60", gPanelFps60 = !gPanelFps60); break;
    case ROW_TALL: Port_SettingSave("scene_height", gRsx3dHeight = gRsx3dHeight == 0 ? 448 : gRsx3dHeight < 576 ? 576 : gRsx3dHeight < 720 ? 720 : 0); break;
    case ROW_SMOOTH: gRsxOptions ^= RSX_SMOOTH; Port_SettingSave("smooth_edges", row_on(row)); break;
    case ROW_METER: Port_SettingSave("meter", sMeter = !sMeter); break;
    default: Port_SettingSave("fx_off", gPanelFxOff ^= kRow[row].fx); break;
    }
    Port_DiagPanel(kRow[row].name, row_on(row));
}

/* What a pad says (ps3pad.c's frame), before the game has it. */
void Panel_Pad(int socket, unsigned char *data) {
    enum { LEFT = 0x8000, DOWN = 0x4000, RIGHT = 0x2000, UP = 0x1000, BOTH = 0x0600, CROSS = 0x40, CIRCLE = 0x20 };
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
        sRow = (sRow + ((hit & DOWN) != 0) + ((hit & UP) != 0) * (ROWS - 1)) % ROWS;
        if (hit & (CROSS | LEFT | RIGHT)) {
            row_turn(sRow);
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

/* From the space to Z, five columns each, the top row in bit 0. */
static const uint8_t kFont[59][5] = {
    {0, 0, 0, 0, 0}, {0, 0, 0x5F, 0, 0}, {0, 7, 0, 7, 0}, {0x14, 0x7F, 0x14, 0x7F, 0x14}, {0x24, 0x2A, 0x7F, 0x2A, 0x12},
    {0x23, 0x13, 8, 0x64, 0x62}, {0x36, 0x49, 0x56, 0x20, 0x50}, {0, 8, 7, 3, 0}, {0, 0x1C, 0x22, 0x41, 0}, {0, 0x41, 0x22, 0x1C, 0},
    {0x2A, 0x1C, 0x7F, 0x1C, 0x2A}, {8, 8, 0x3E, 8, 8}, {0, 0x40, 0x30, 0, 0}, {8, 8, 8, 8, 8}, {0, 0, 0x60, 0x60, 0}, {0x20, 0x10, 8, 4, 2},
    {0x3E, 0x51, 0x49, 0x45, 0x3E}, {0, 0x42, 0x7F, 0x40, 0}, {0x72, 0x49, 0x49, 0x49, 0x46}, {0x21, 0x41, 0x49, 0x4D, 0x33},
    {0x18, 0x14, 0x12, 0x7F, 0x10}, {0x27, 0x45, 0x45, 0x45, 0x39}, {0x3C, 0x4A, 0x49, 0x49, 0x31}, {0x41, 0x21, 0x11, 9, 7},
    {0x36, 0x49, 0x49, 0x49, 0x36}, {0x46, 0x49, 0x49, 0x29, 0x1E}, {0, 0, 0x14, 0, 0}, {0, 0x40, 0x34, 0, 0}, {0, 8, 0x14, 0x22, 0x41},
    {0x14, 0x14, 0x14, 0x14, 0x14}, {0, 0x41, 0x22, 0x14, 8}, {2, 1, 0x59, 9, 6}, {0x3E, 0x41, 0x5D, 0x59, 0x4E},
    {0x7C, 0x12, 0x11, 0x12, 0x7C}, {0x7F, 0x49, 0x49, 0x49, 0x36}, {0x3E, 0x41, 0x41, 0x41, 0x22}, {0x7F, 0x41, 0x41, 0x41, 0x3E},
    {0x7F, 0x49, 0x49, 0x49, 0x41}, {0x7F, 9, 9, 9, 1}, {0x3E, 0x41, 0x41, 0x51, 0x73}, {0x7F, 8, 8, 8, 0x7F}, {0, 0x41, 0x7F, 0x41, 0},
    {0x20, 0x40, 0x41, 0x3F, 1}, {0x7F, 8, 0x14, 0x22, 0x41}, {0x7F, 0x40, 0x40, 0x40, 0x40}, {0x7F, 2, 0x1C, 2, 0x7F}, {0x7F, 4, 8, 0x10, 0x7F},
    {0x3E, 0x41, 0x41, 0x41, 0x3E}, {0x7F, 9, 9, 9, 6}, {0x3E, 0x41, 0x51, 0x21, 0x5E}, {0x7F, 9, 0x19, 0x29, 0x46}, {0x26, 0x49, 0x49, 0x49, 0x32},
    {3, 1, 0x7F, 1, 3}, {0x3F, 0x40, 0x40, 0x40, 0x3F}, {0x1F, 0x20, 0x40, 0x20, 0x1F}, {0x3F, 0x40, 0x38, 0x40, 0x3F}, {0x63, 0x14, 8, 0x14, 0x63},
    {3, 4, 0x78, 4, 3}, {0x61, 0x59, 0x49, 0x4D, 0x43}};

#define DOT_X 1.2f   /* a dot of the letters in the 512 x 448 that the HUD is laid out in: three pixels of 720p each way */
#define DOT_Y 1.8667f
#define LINE (11.0f * DOT_Y)
#define COLUMNS 29

static void line(void (*rect)(float, float, float, float, unsigned), float x, float y, const char *text, unsigned rgba) {
    for (; *text != '\0'; text++, x += 6.0f * DOT_X) {
        int c, top, end;

        for (c = 0; c < 5; c++) {
            unsigned dots = *text >= ' ' && *text <= 'Z' ? kFont[*text - ' '][c] : 0;

            for (top = 0; dots >> top != 0; top = end) {
                for (; !(dots >> top & 1); top++) {
                }
                for (end = top; dots >> end & 1; end++) {
                }
                rect(x + (float)c * DOT_X, y + (float)top * DOT_Y, x + (float)(c + 1) * DOT_X, y + (float)end * DOT_Y, rgba);
            }
        }
    }
}

void Panel_Draw(void (*rect)(float x0, float y0, float x1, float y1, unsigned rgba)) {
    const float x = 40.0f, y = sOpen ? 110.0f : 400.0f;
    char text[COLUMNS + 1];
    int i;

    if (!sOpen && !sMeter) {
        return;
    }
    rect(x - 8.0f, y - 8.0f, x + 6.0f * DOT_X * COLUMNS + 8.0f, y + LINE * (float)(sOpen ? ROWS + 3 : 1) + 4.0f, 0x00001860u);
    snprintf(text, sizeof(text), "%u FPS  CHIP %u.%u MS  %uP", sFps, sRsxTenths / 10, sRsxTenths % 10, (unsigned)gRsx3dSize[1]);
    line(rect, x, y, text, 0xFFE04080u);
    for (i = 0; sOpen && i < ROWS; i++) {
        char height[8];
        snprintf(height, sizeof(height), gRsx3dHeight == 0 ? "AUTO" : "%d", gRsx3dHeight);
        snprintf(text, sizeof(text), "%c %-22s %s", i == sRow ? '>' : ' ', kRow[i].name, i == ROW_TALL ? height : row_on(i) ? "SI" : "NO");
        line(rect, x, y + LINE * ((float)i + 1.5f), text, i == sRow ? 0xFFFFFF80u : 0xA0B0C080u);
    }
    if (sOpen) {
        line(rect, x, y + LINE * ((float)ROWS + 2.0f), "X CAMBIA   O CIERRA", 0x80FFA080u);
    }
}
