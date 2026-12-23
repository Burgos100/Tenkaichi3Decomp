/* Where the time of a display list goes (port/ps3/ps3diag.c writes it into the console test's log): ListPart(p) puts
   the time since the last call down to the part in force, puts p in force and returns the one before. In ticks of the
   processor's timebase, which are read in a few cycles: no division and no system call where there are thousands. */
#ifndef PS3PARTS_H
#define PS3PARTS_H
#include <stdint.h>

enum { PART_VIF, PART_VU, PART_GIF, PART_UPLOAD, PART_HASH, PART_TEXTURE, PART_RSX, PART_WAIT, PART_NONE, PARTS }; /* (NONE: between two lists) */
extern uint64_t gListPart[PARTS], gListPartAt; /* ps3diag.c */
extern int gListPartNow;
extern void Port_DiagList(int skipped); /* the list has ended: its parts go into the totals */

static inline int ListPart(int p) {
    uint64_t t;
    int was = gListPartNow;

    __asm__ __volatile__("mftb %0" : "=r"(t));
    gListPart[was] += t - gListPartAt;
    gListPartAt = t;
    gListPartNow = p;
    return was;
}
#endif
