/*
 * Sound banks: five words { 3, bodyOfs, hdOfs, seqOfs, endOfs } and three sections. The body is ADPCM (bytes). The
 * other two are Sony's HD and SQ tables, made of chunks whose 8-byte tag stays as it is on the disc ("IECSigaV").
 * Offsets inside a chunk count from the chunk. Converted, as read by sys/snd.c and by the PC's gs/snd_se.c:
 *   hd   Head (at 0x10): its words from +8 on; +0x20 = offset of Vagi in hd, +0x24 = offset of Setb
 *        Vagi: +8 size, +0xC highest sample, +0x10 offsets, then per sample { u32 offset in body, u16 Hz, u8 loop, u8 }
 *        Setb: +8 size, u16 sample number at +0x24 + timbre * u8[+0x20]; u8[+0x22] = highest timbre
 *   seq  Sequ (at 0x10): its words from +8 on; +0x18 = offset of Sesq in seq
 *        Sesq: +8 size, +0x24 highest sequence, +0x34 offsets; the sequences' commands are bytes
 * Everything else in Setb and Sesq (envelopes, the sequences' own headers) is still little-endian: nobody reads it.
 */
#include <string.h>
#include "le.h"

#define VAG_MAX 0x80 /* SND_VAG_MAX: the most samples SndHd_GetLoopBits has room for */

/* The chunk at ofs of a section of size bytes when it has that tag, at least min bytes and fits; else NULL. */
static uint8_t *chunk_at(uint8_t *section, uint32_t size, uint32_t ofs, const char *tag, uint32_t min) {
    uint8_t *c = section + ofs;
    if ((ofs & 3) || size < min || ofs > size - min || memcmp(c, tag, 8) != 0) return NULL;
    return Le_32(c + 8) >= min && Le_32(c + 8) <= size - ofs ? c : NULL;
}

int Le_ConvertSound(int id, uint8_t *file, uint32_t size) {
    uint32_t body, hdOfs, seqOfs, end, i, n, timbres, seqs, rec;
    uint8_t *hd, *seq, *head, *vagi, *setb, *sequ, *sesq;
    (void)id;

    if (size < 0x14 || Le_32(file) != 3) return 0;
    body = Le_32(file + 4);
    hdOfs = Le_32(file + 8);
    seqOfs = Le_32(file + 0xC);
    end = Le_32(file + 0x10);
    if (body < 0x14 || body > hdOfs || hdOfs > seqOfs || seqOfs > end || end > size) return 0;
    if ((body | hdOfs | seqOfs) & 3) return 0;
    hd = file + hdOfs;
    seq = file + seqOfs;

    if ((head = chunk_at(hd, seqOfs - hdOfs, 0x10, "IECSdaeH", 0x40)) == NULL) return 0;
    if ((vagi = chunk_at(hd, seqOfs - hdOfs, Le_32(head + 0x20), "IECSigaV", 0x10)) == NULL) return 0;
    if ((setb = chunk_at(hd, seqOfs - hdOfs, Le_32(head + 0x24), "IECSbteS", 0x24)) == NULL) return 0;
    if ((sequ = chunk_at(seq, end - seqOfs, 0x10, "IECSuqeS", 0x20)) == NULL) return 0;
    if ((sesq = chunk_at(seq, end - seqOfs, Le_32(sequ + 0x18), "IECSqseS", 0x34)) == NULL) return 0;

    n = Le_32(vagi + 0xC);
    if (n >= VAG_MAX || 0x10 + (n + 1) * 12 > Le_32(vagi + 8)) return 0;
    for (i = 0; i <= n; i++) { /* the records follow the offsets: SndHd_GetLoopFlags counts on it */
        uint32_t o = 0x10 + (n + 1) * 4 + i * 8;
        if (Le_32(vagi + 0x10 + i * 4) != o || Le_32(vagi + o) >= hdOfs - body) return 0;
    }
    rec = setb[0x20];
    timbres = setb[0x22];
    if (rec < 2 || 0x24 + (timbres + 1) * rec > Le_32(setb + 8)) return 0;
    seqs = Le_32(sesq + 0x24);
    if (seqs >= 0x100 || 0x34 + (seqs + 1) * 4 > Le_32(sesq + 8)) return 0;
    for (i = 0; i <= seqs; i++) {
        if (Le_32(sesq + 0x34 + i * 4) > Le_32(sesq + 8) - 0x18) return 0;
    }

    /* the layout is the expected one: nothing was changed before this point */
    Le_Swap(file, 4, 5);
    Le_Swap(head + 8, 4, (0x40 - 8) / 4);
    Le_Swap(vagi + 8, 4, 2 + n + 1);
    for (i = 0; i <= n; i++) {
        Le_Swap(vagi + 0x10 + (n + 1) * 4 + i * 8, 4, 1);
        Le_Swap(vagi + 0x10 + (n + 1) * 4 + i * 8 + 4, 2, 1);
    }
    Le_Swap(setb + 8, 4, 1);
    for (i = 0; i <= timbres; i++) Le_Swap(setb + 0x24 + i * rec, 2, 1);
    Le_Swap(sequ + 8, 4, (0x20 - 8) / 4);
    Le_Swap(sesq + 8, 4, 1);
    Le_Swap(sesq + 0x24, 4, 1);
    Le_Swap(sesq + 0x34, 4, seqs + 1);
    return 1;
}
