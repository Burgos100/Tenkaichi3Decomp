/*
 * What the game and the port call of the parts this version leaves out: each function answers what the PC's own
 * answers with that part off, and does nothing else. Classified one by one, by their callers. A function that is
 * missing everywhere gets a placeholder from port/tools/ps3link.py, which says its name in the log when called:
 * once it is understood it is written, or its answer comes here.
 */
#include <stddef.h>
#include <stdint.h>

/* ---- online play (gs/net.c, gs/net_lobby.c, spec_menu.c; the rest of it in ps3mix.c) ---- */
/* Not 0, which is the first player: with 0 a two player fight drew only that one's effects while one view filled the
   screen, and "Return to Vs Menu" went to the main menu. */
int Port_NetView(void) { return -1; }
int Port_NetLobbyOwnerSide(void) { return -1; }
int Port_NetMe(void) { return 0; } /* (asked only during a match) */
int Port_NetFixedStart(void) { return 0; }
int Port_NetWarp(void) { return 0; }
int Port_NetResim(void) { return 0; }
int Port_NetSpecSkip(void) { return 0; }
int Port_NetSideOptions(int *camera, int *shake) { (void)camera; (void)shake; return 0; } /* 0: the save's own */
int Port_HudSwap(void) { return 0; }
int Port_NetMenuListed(void) { return 0; }
int Port_LobbyWantsScreen(void) { return 0; }
void Port_NetMenuOpen(void) {}
void Port_NetBeginTick(unsigned tick) { (void)tick; }
void Port_NetInput(int player, unsigned char *data) { (void)player; (void)data; } /* (called only during a match) */
void Port_NetLeave(void) {}
void Port_LobbyAuto(void) {}
void *PortSpecMenu_Text(int k) { (void)k; return NULL; } /* (texts only a match's menus have) */
/* going back to an earlier moment of the game (gs/state.c) */
int gPortResim;
void Port_SessionPoll(void) {}
void Port_SyncTest(unsigned vblank) { (void)vblank; }

/* ---- the PC's window (gs/ui.cpp, quit_dialog.c, headless.c) ---- */
int gPortOverlayOpen;
int Ui_QuitAsk(void) { return 0; } /* 0: there is no window to ask in. The console's own menu closes the game. */
void Ui_LanguageChosen(const char *locale) { (void)locale; }
void PortQuit_Draw(int vsyncs) { (void)vsyncs; }
void Port_UiSaving(int state) { (void)state; } /* the save icon */

/* ---- the script mods and the two optional techniques (mods_game.c, bt3_*.c): the game's own camera and rules ---- */
void PortMods_GameTick(void) {}
void Port_ModsCamera(int side, int objId, int pos, int rot) { (void)side; (void)objId; (void)pos; (void)rot; }
int Port_ModsCamZoom(int side) { (void)side; return 1000; } /* thousandths */
int Port_ModsCamCollide(int side) { (void)side; return 0; }
/* (the rules are a struct of 8 bytes, which the game's files take back in a register) */
uint64_t Bt3Gameplay_MakeRules(int zcounter2, int bombardment) { (void)zcounter2; (void)bombardment; return 0; }
int Bt3Gameplay_BeginMatch(const void *rules, int origin) { (void)rules; (void)origin; return 0; }
void Bt3Gameplay_EndMatch(void) {}
int Bt3Gameplay_ZCounter2Enabled(void) { return 0; }
int Bt3Gameplay_BombardmentEnabled(void) { return 0; }
void Bt3ZCounter2_Reset(void) {}
void *Bt3ZCounter2_ModelOverride(void *fighter) { (void)fighter; return NULL; } /* NULL: the fighter's own */
/* (called only with their technique enabled) */
void Bt3ZCounter2_Capture(void *fighter) { (void)fighter; }
void Bt3ZCounter2_BeforeHit(void *attacker) { (void)attacker; }
int Bt3Bombardment_GetPrevForDashEnter(void *chr, int enabled) { (void)chr; (void)enabled; return 0; }
int Bt3Bombardment_GetAnimationForDashDecide(void *chr, int enabled) { (void)chr; (void)enabled; return 0; }
void Bt3Bombardment_RequestContactStop(void *chr, int enabled) { (void)chr; (void)enabled; }

/* ---- the screen reader (a11y_game.c) ---- */
void PortA11y_GameTick(void) {}
void PortA11y_FontText(int kind, int arg, int flags) { (void)kind; (void)arg; (void)flags; }

/* ---- the PC's settings of the picture and the pad, each at its default (gs/gs_draw.c, gs/gs_input.c) ---- */
int Port_FxOff(int bit) { (void)bit; return 0; }
int Port_HudLayout(void) { return 0; }
int Port_ClashSquare(void) { return 0; }
void Port_WallMesh(void) {} /* only for in-between pictures */
/* The names of stages and songs added from outside the disc: Ready stays 0, so the menus write them with the game's
   font instead of asking the renderer. */
volatile int gUiNameX, gUiNameY, gUiNameW, gUiNameH, gUiNameIdx = -1, gUiNameReady;
volatile int gUiSongX, gUiSongY, gUiSongW, gUiSongH, gUiSongIdx = -1, gUiSongReady, gUiSongLit;
int gPortStageReplaceCount, gPortReplaceOld[16], gPortReplaceNew[16]; /* BT3_STAGE's replacements */

/* ---- the PC's tests, asked for with environment variables ---- */
int Port_RumbleTest(void) { return 0; }
void Port_ClashLog(int player, const char *what, int fromInput, int total, int frame) {
    (void)player; (void)what; (void)fromInput; (void)total; (void)frame;
}
void Port_SongDebug(int state, int idx, int px, int py, int cx, int cy) {
    (void)state; (void)idx; (void)px; (void)py; (void)cx; (void)cy;
}
void Port_TestSlow(int what, int amount) { (void)what; (void)amount; }
uint64_t gDrawVuNs; /* gs_core.c adds its time here for the PC's log */

/* ---- the system ---- */
/* No other disc can be put in: Disc Fusion never finds one of the earlier games' (the port has its modes open). */
int sceCdSearchFile(void *file, const char *name) { (void)file; (void)name; return 0; }
/* PC: where the program's own file is. No such thing here, and its callers then use their other folders. */
long readlink(const char *path, char *out, size_t size) { (void)path; (void)out; (void)size; return -1; }
