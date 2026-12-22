/*
 * Runs the converters on a PC over the disc's own files. The ones a converter rejects are printed by le.c.
 *   gcc -Wall -g -fsanitize=address,undefined -o le_check port/ps3/le/le*.c     (without the sanitizers on MinGW)
 *   le_check <folder of PZS3US1.AFS> <first id> [last id] [dump file]
 *   le_check save [save file of a PS2 card or of the PC version]
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "le.h"

/* The save files: there and back without loss, native files of old builds accepted, damaged ones refused untouched. */
static int check_save(const char *path) {
    static const uint32_t sizes[] = {0x4000, 0x1AC00, 0x38};
    static uint8_t a[0x1AC00], b[0x1AC00];
    int i;
    uint32_t k;
    for (i = 0; i < 3; i++) {
        for (k = 0; k < sizes[i]; k++) a[k] = (uint8_t)(k * 7 + k / 251);
        memcpy(b, a, sizes[i]);
        assert(Le_SaveToDisk(a, sizes[i]) && Le_SaveToNative(a, sizes[i]));
        assert(memcmp(a + 0x10, b + 0x10, sizes[i] - 0x10) == 0);
        memcpy(b, a, sizes[i]);
        assert(Le_SaveToNative(a, sizes[i]) && memcmp(a, b, sizes[i]) == 0);
        a[0x20] ^= 1;
        b[0x20] ^= 1;
        assert(!Le_SaveToNative(a, sizes[i]) && memcmp(a, b, sizes[i]) == 0);
    }
    /* one field of each width of the system save, little-endian, where the PPU must find it */
    memset(a, 0, sizeof(a));
    a[0xC15] = 1; a[0x20C] = 5; a[0x2D40 + 0x15] = 2; a[0x1808 + 0x31] = 3; a[0x2EC9] = 4;
    a[4] = 5; a[0] = 10; /* its sum: 1 + 2 + 3 + 4 at odd places, 5 at an even one */
    assert(Le_SaveToNative(a, 0x4000));
    assert(a[0xC12] == 1 && a[0x20F] == 5 && a[0x2D40 + 0x14] == 2 && a[0x1808 + 0x32] == 3 && a[0x2EC9] == 4);
    if (path != NULL) {
        FILE *f = fopen(path, "rb");
        uint32_t size = f != NULL ? (uint32_t)fread(a, 1, sizeof(a), f) : 0;
        memcpy(b, a, sizeof(a));
        if (!Le_SaveToNative(a, size) || !Le_SaveToDisk(a, size) || memcmp(a, b, size) != 0) {
            printf("%s: refused, or changed by the round trip\n", path);
            return 1;
        }
    }
    printf("save files: ok\n");
    return 0;
}

int main(int argc, char **argv) {
    char path[1024];
    FILE *f;
    int id, first, last;
    if (argc > 1 && strcmp(argv[1], "save") == 0) return check_save(argc > 2 ? argv[2] : NULL);
    if (argc < 3) {
        fprintf(stderr, "usage: le_check <AFS folder> <first id> [last id] [dump file]\n");
        return 2;
    }
    first = (int)strtol(argv[2], NULL, 0);
    last = argc > 3 ? (int)strtol(argv[3], NULL, 0) : first;
    if (first < 1 || last > 0xD47) {
        fprintf(stderr, "ids 1 to 0xD47\n");
        return 2;
    }
    snprintf(path, sizeof(path), "%s/PZS3US1.AFS", argv[1]);
    f = fopen(path, "rb");
    if (f == NULL) {
        perror(path);
        return 2;
    }
    for (id = first; id <= last; id++) {
        uint8_t e[8], *file;
        uint32_t size, padded;
        if (fseek(f, 8 + (id - 1) * 8, SEEK_SET) || fread(e, 1, 8, f) != 8) return 2;
        size = Le_32(e + 4);
        padded = (size + 2047) & ~2047u; /* the game passes whole sectors */
        if (size == 0) continue;
        file = calloc(1, padded);
        if (file == NULL || fseek(f, (long)Le_32(e), SEEK_SET) || fread(file, 1, size, f) != size) {
            fprintf(stderr, "file %#x: cannot read\n", id);
            return 2;
        }
        Port_FileToNative(id, file, (int)padded);
        if (argc > 4 && id == first) {
            FILE *o = fopen(argv[4], "wb");
            if (o == NULL || fwrite(file, 1, padded, o) != padded || fclose(o)) return 2;
        }
        free(file);
    }
    printf("checked %#x to %#x\n", first, last);
    return 0;
}
