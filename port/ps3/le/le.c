#include <stdio.h>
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
void Port_FileToNative(int id, void *file, int size) {
    int ok = 1;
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
