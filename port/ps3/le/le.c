#include <stdio.h>
#include <string.h>
#include "le.h"

void Le_Swap(void *p, uint32_t width, uint32_t count) {
    uint8_t *b = p;
    uint32_t i, k;
    for (i = 0; i < count; i++, b += width) {
        for (k = 0; k < width / 2; k++) {
            uint8_t t = b[k];
            b[k] = b[width - 1 - k];
            b[width - 1 - k] = t;
        }
    }
}

/* The id ranges are those of docs/systems/files_and_assets.md. */
unsigned gLeLoads; /* files so far: port/src/gs/gs_vu1.c keeps models, whose memory the next one may take */

void Port_FileToNative(int id, void *file, int size) {
    int ok = 1;
    gLeLoads++;
    if (file == NULL || size <= 0) return;
    if (id == 2 || id == 3 || id == 6 || id == 7) ok = Le_ConvertBattle(id, file, (uint32_t)size);
    else if (id >= 8 && id < 0x14A) ok = Le_ConvertFighter(id, file, (uint32_t)size);
    else if (id >= 0x14A && id < 0x171) ok = Le_ConvertSound(id, file, (uint32_t)size);
    else if (id >= 0x171 && id < 0x1C1) ok = Le_ConvertStage(id, file, (uint32_t)size);
    else if (id >= 0x1FF && id < 0x2F9) ok = Le_ConvertBattle(id, file, (uint32_t)size);
    else if (id >= 0x590 && id < 0xBDA) ok = Le_ConvertChara(id, file, (uint32_t)size);
    else if (id >= 0xBDA && id < 0xD1C) ok = Le_ConvertSound(id, file, (uint32_t)size);
    else if (id >= 0xD1C && id < 0xD48) ok = Le_ConvertChara(id, file, (uint32_t)size);
    if (!ok) {
        fprintf(stderr, "bt3: file %#x not converted: unexpected layout (%d bytes)\n", id, size);
        fflush(stderr);
    }
}

/*
 * The memory card files: the system save, the replays (or only their header) and icon.sys. On the console's disk they
 * are byte for byte those of a PS2 card or of the PC version; port/src/plat_mc.c converts them as they are read and
 * written, and the game only sees native order. Layouts: SaveData (sys/save.h, with the menus' own views of its byte
 * records), McFlowReplayFile (sys/mcflow_a.h), BattleSetup and BtlReplayTrack.
 */
/* fields: one digit per field (its bytes), repeated from the end of the row before up to end */
typedef struct { uint32_t end; const char *fields; } SaveRow;

static const SaveRow sSystem[] = {
    {0x210, "4"},   {0x288, "441111"},     {0x28C, "1"},  {0x73C, "111111114"}, {0x778, "441111"}, {0x780, "4"},
    {0xA08, "111111114"}, {0xC10, "4"},    {0xC30, "8"},  {0x1808, "4"},
    {0x2D40, "2222222222222222" "22222222" "422"},        {0x2EC8, "22222222" "4224"}, {0x3028, "1"}, {0x4000, "4"},
    {0, NULL}};

#define MEMBER "44444" "22222222" "4444444444444444"
#define SIDE(at) {(at) + 4, "4"}, {(at) + 0x1F8, MEMBER}, {(at) + 0x210, "4"}, {(at) + 0x250, "8"}, {(at) + 0x270, "4"}
#define TRACK(at) {(at) + 0x4650, "1"}, {(at) + 0xD2F8, "4"}
static const SaveRow sReplay[] = {
    {0x38, "4"}, {0x3C, "1"}, {0xF8, "4"}, SIDE(0xF8), SIDE(0x368), {0x5E0, "4"},
    TRACK(0x5E0), TRACK(0xD8D8), {0x1ABE0, "4"}, {0x1AC00, "1"}, {0, NULL}};

static const SaveRow sReplayHeader[] = {{0x38, "4"}, {0, NULL}};
static const SaveRow sIcon[] = {{4, "1"}, {8, "2"}, {0xC0, "4"}, {964, "1"}, {0, NULL}};

static const SaveRow *rows_of(uint32_t size) {
    return size == 0x4000 ? sSystem : size == 0x1AC00 ? sReplay : size == 0x38 ? sReplayHeader : size == 964 ? sIcon : NULL;
}

static void swap(uint8_t *file, const SaveRow *row) {
    uint32_t at = 0;
    for (; row->fields != NULL; row++) {
        const char *f = row->fields;
        while (at < row->end) {
            Le_Swap(file + at, (uint32_t)(*f - '0'), 1);
            at += (uint32_t)(*f - '0');
            if (*++f == '\0') f = row->fields;
        }
    }
}

/* McCard_Checksum's sum: even bytes, and odd bytes times 256. It depends on the byte order of what it covers. */
static uint32_t sum(const uint8_t *p, uint32_t size) {
    uint32_t s = 0, i;
    for (i = 0; i < size; i++) s += (uint32_t)p[i] << ((i & 1) * 8);
    return s & 0xFFFF;
}

/* The two words in front of a block of size bytes: its sum's high and low byte. big = their byte order. */
static int sum_ok(const uint8_t *p, uint32_t size, int big) {
    uint32_t s = sum(p + 8, size - 8);
    uint8_t want[8] = {0};
    want[big ? 3 : 0] = (uint8_t)(s >> 8);
    want[big ? 7 : 4] = (uint8_t)s;
    return memcmp(p, want, 8) == 0;
}

static void sum_put(uint8_t *p, uint32_t size, int big) {
    uint32_t s = sum(p + 8, size - 8);
    memset(p, 0, 8);
    p[big ? 3 : 0] = (uint8_t)(s >> 8);
    p[big ? 7 : 4] = (uint8_t)s;
}

/* The header has a sum of its own at +8, and is also read alone: then the file's sum cannot be checked. */
static int sums_ok(const uint8_t *file, uint32_t size, int big) {
    return (size == 0x38 || sum_ok(file, size, big)) && (size == 0x4000 || sum_ok(file + 8, 0x30, big));
}

static void sums_put(uint8_t *file, uint32_t size, int big) {
    if (size != 0x4000) sum_put(file + 8, 0x30, big);
    if (size != 0x38) sum_put(file, size, big);
}

int Le_SaveToNative(uint8_t *file, uint32_t size) {
    const SaveRow *rows = rows_of(size);
    if (rows == NULL || size == 964) return 0;
    if (sums_ok(file, size, 0)) {
        swap(file, rows);
        sums_put(file, size, 1);
        return 1;
    }
    /* Written by this port before it had a converter: native as it is.
       shortcut: such a file whose sum is exactly 0 is taken for a little-endian one, until those files are gone */
    return sums_ok(file, size, 1);
}

int Le_SaveToDisk(uint8_t *file, uint32_t size) {
    const SaveRow *rows = rows_of(size);
    if (rows == NULL) return 0;
    swap(file, rows);
    if (size != 964) sums_put(file, size, 0);
    return 1;
}
