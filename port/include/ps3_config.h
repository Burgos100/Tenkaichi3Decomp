#ifndef BT3_PS3_CONFIG_H
#define BT3_PS3_CONFIG_H

/* Temporary XMB/save-data identity selected for the first PS3 package. */
#ifndef PS3_TITLE_ID
#define PS3_TITLE_ID "BT3P00001"
#endif

/* The two folders of a run, found once at the start (port/ps3/ps3paths.c). Both return a path good for the next few
   calls only. Nothing else in the program names a folder of the console, but for the saves (plat_mc.c). */
void Port_PathsInit(const char *program);    /* argv[0] */
const char *Port_GamePath(const char *name);  /* beside EBOOT.BIN: read only when the game is a disc folder */
const char *Port_WritePath(const char *name); /* for what the port writes; "" (no file opens) if nothing can be written */
const char *Port_LogPath(const char *name);   /* the console test's log: a USB drive first */
int Port_Installed(void);                     /* on the hard disk (a PKG, RPCS3), not a disc folder */

/* The disc tree as it is on the disc: DATA/PZS3US0.AFS ... (the port reads the archives in place). */
#define PS3_DATA_ROOT Port_GamePath("bt3-usa")
#define PS3_EBOOT_PATH Port_GamePath("EBOOT.BIN")
#ifndef PS3_SD_ICON
#define PS3_SD_ICON Port_GamePath("ICON0.PNG")
#endif

#endif
