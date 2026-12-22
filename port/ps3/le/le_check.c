/*
 * Runs the converters on a PC over the disc's own files. The ones a converter rejects are printed by le.c.
 *   gcc -Wall -g -fsanitize=address,undefined -o le_check port/ps3/le/le*.c     (without the sanitizers on MinGW)
 *   le_check <folder of PZS3US1.AFS> <first id> [last id] [dump file]
 */
#include <stdio.h>
#include <stdlib.h>
#include "le.h"

int main(int argc, char **argv) {
    char path[1024];
    FILE *f;
    int id, first, last;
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
