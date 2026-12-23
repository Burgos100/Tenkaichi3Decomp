/* The SPU's part of ps3bench.c: how long it takes to put a megabyte (of zeros) into video memory, and to get one from main. */
#include <stdint.h>
#include <spu_intrinsics.h>
#include <spu_mfcio.h>
#include <sys/spu_thread.h>

#define SIZE (1024u * 1024u)
#define PIECE 0x4000u
static uint8_t sPiece[4][PIECE] __attribute__((aligned(128)));
static uint32_t sTicks[4] __attribute__((aligned(16)));

int main(uint64_t video, uint64_t memory, uint64_t result) { /* (the start-up code loses a fourth) */
    uint32_t get, at, from;

    for (get = 0; get < 2; get++) {
        spu_writech(SPU_WrDec, 0xFFFFFFFFu);
        from = spu_readch(SPU_RdDec);
        for (at = 0; at < SIZE; at += PIECE) {
            uint32_t k = at / PIECE & 3; /* four on their way, each when its last is there */
            mfc_write_tag_mask(1u << k);
            mfc_read_tag_status_all();
            if (get) {
                mfc_get(sPiece[k], memory + at, PIECE, k, 0, 0);
            } else {
                mfc_put(sPiece[k], video + at, PIECE, k, 0, 0);
            }
        }
        mfc_write_tag_mask(15);
        mfc_read_tag_status_all();
        sTicks[get] = from - spu_readch(SPU_RdDec);
    }
    sTicks[2] = 1;
    mfc_put(sTicks, result, 16, 0, 0, 0);
    mfc_read_tag_status_all();
    spu_thread_exit(0); /* (LV2 does not know how the C library would end it) */
    return 0;
}
