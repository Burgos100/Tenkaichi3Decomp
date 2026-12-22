#ifndef PORT_PS3_LE_H
#define PORT_PS3_LE_H
/*
 * The disc's files are little-endian and the PPU is big-endian. Every battle file is turned into native order
 * once, right after it is read (sys/file.c calls Port_FileToNative), so the game's own code reads it as it is.
 * A reader must therefore never use Port_ReadLe* on data that comes from a converted file.
 *
 * One converter per kind of file, le_<kind>.c. Each swaps only the numeric fields it knows and the VIF streams made
 * only of NOP, MSCNT and UNPACK V4-32, which are 32-bit words throughout (pixels and ADPCM samples stay). It checks
 * offsets against size before following them and returns 1, or 0 when the file does not look as expected
 * (Port_FileToNative then logs it). The code is byte-wise, so le_check.c runs the same converters on a PC over
 * every file of the disc.
 */
#include <stdint.h>

static inline uint16_t Le_16(const void *p) { const uint8_t *b = p; return (uint16_t)(b[0] | b[1] << 8); }
static inline uint32_t Le_32(const void *p) {
    const uint8_t *b = p;
    return b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
}

/* Reverses the bytes of count values of width (2, 4 or 8) bytes. Not idempotent: once per load. */
void Le_Swap(void *p, uint32_t width, uint32_t count);

int Le_ConvertSound(int id, uint8_t *file, uint32_t size);     /* le_snd.c: sound banks */
int Le_ConvertChara(int id, uint8_t *file, uint32_t size);     /* le_chara.c: fighter models and animations, battle objects */
int Le_ConvertAnim(uint8_t *anim, uint32_t size);              /* le_chara.c: one motion, after Bpe_Decode */
int Le_ConvertFighter(int id, uint8_t *file, uint32_t size);   /* le_battle.c: portraits of the team panel (8-0x149) */
int Le_ConvertBattle(int id, uint8_t *file, uint32_t size);    /* le_battle.c: common battle files (2, 3), HUD (6, 7), scripts and story texts (0x1FF-0x2F8) */

/* Effect set (EftEmit_LoadSet) whose head is entry idx of pack; the pack's table must still be little-endian and is
   left so. apply = 0 only checks, so that the caller can check a whole file before changing it. le_battle.c. */
int Le_ConvertEftSet(uint8_t *pack, uint32_t size, uint32_t idx, int apply);

/* "CMAn" camera animation; apply as above. le_battle.c. */
int Le_ConvertCamAnim(uint8_t *anim, uint32_t size, int apply);

int Le_ConvertStage(int id, uint8_t *file, uint32_t size);     /* le_stage.c: stages and stage transitions */

/* Memory card files (le.c), told apart by their size. ToNative also takes the native files of earlier builds; 0 = not
   a sound save (its sums are wrong), left as it was. ToDisk makes the sums too; 0 = another kind of file. */
int Le_SaveToNative(uint8_t *file, uint32_t size);
int Le_SaveToDisk(uint8_t *file, uint32_t size);

/* Converts file id (File_OpenById's numbering), just read into file. Files of other kinds are left alone. */
void Port_FileToNative(int id, void *file, int size);

#endif
