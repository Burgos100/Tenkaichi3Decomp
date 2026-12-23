#include "common.h"
#include "sys/heap.h"
#if defined(PORT_PS3)
#include "../../port/src/port_addr.h"
#endif

extern void *malloc(u32 size);
s32 Mem_Align4Pad(u32 value);
s32 Mem_Align4Rem(u32 value);

extern HeapBlock *gHeapStart[HEAP_COUNT];
extern HeapBlock *gHeapEnd[HEAP_COUNT];
extern s32 gHeapSize[HEAP_COUNT];
/* Written by the setters below and cleared by Heap_Init, but never read: leftovers of a debug feature. */
extern s32 gHeapDebugValue;
extern u8 gHeapDebugFlag;
extern s32 gHeapDebugUnused;
extern u8 D_3BE71C[];
extern s32 gHeapUnk70[HEAP_COUNT];
extern s32 gHeapUnk78[HEAP_COUNT];

void Heap_ReportBadFree(void);

u32 Heap_BlockData(HeapBlock *block) {
#if defined(PORT_PS3)
    return Port_Addr((u8 *)block + sizeof(HeapBlock));
#else
    return (u32)block + sizeof(HeapBlock);
#endif
}

/* Game pointer fields are 32-bit PS2 addresses. PS3 backing lives in PPU BSS. */
static HeapBlock *Heap_DecodeBlock(HeapBlock *block) {
#if defined(PORT_PS3)
    return block != NULL ? (HeapBlock *)Port_Ptr((u32)block) : NULL;
#else
    return block;
#endif
}

static HeapBlock *Heap_EncodeBlock(HeapBlock *block) {
#if defined(PORT_PS3)
    return block != NULL ? (HeapBlock *)Port_Addr(block) : NULL;
#else
    return block;
#endif
}

void Heap_InitFreeBlock(HeapBlock *block, s32 size) {
    block->magic = HEAP_MAGIC;
    block->align = 0x20;
    block->dataSize = size - 0x20;
    block->used = 0;
    block->fromTail = 0;
    block->size = size;
    block->data = 0;
    *(s32 *)((u8 *)block + size - 4) = size;
}

void Heap_InitUsedBlock(HeapBlock *block, s32 size, s32 dataSize, u32 align, s32 fromTail) {
    u32 data = Heap_BlockData(block);

    block->magic = HEAP_MAGIC;
    block->used = 1;
    block->fromTail = fromTail;
    block->align = align;
    block->size = size;
    block->data = data + (align - data % align) % align;
    block->dataSize = dataSize;
    *(s32 *)((u8 *)block + size - 4) = size;
}

HeapBlock *Heap_PrevBlock(HeapBlock *block) {
    HeapBlock *prev = NULL;

    if (block != NULL) {
        if (block != Heap_DecodeBlock(gHeapStart[0]) && block != Heap_DecodeBlock(gHeapStart[1])) {
            prev = (HeapBlock *)((u8 *)block - *(s32 *)((u8 *)block - 4));
        }
    }
    return prev;
}

HeapBlock *Heap_NextBlock(HeapBlock *block) {
    HeapBlock *next = NULL;

    if (block != NULL) {
        block = (HeapBlock *)((u8 *)block + block->size);
        if (block != Heap_DecodeBlock(gHeapEnd[0]) && block != Heap_DecodeBlock(gHeapEnd[1])) {
            next = block;
        }
    }
    return next;
}

void Heap_Create(void) {
    s32 size = 0x1EFB000 - (u32)D_3BE71C;
    HeapBlock *start;

    size += Mem_Align4Pad(size);
    start = malloc(size);
    gHeapSize[0] = size;
    gHeapEnd[0] = Heap_EncodeBlock((HeapBlock *)((u8 *)start + size));
    gHeapStart[0] = Heap_EncodeBlock(start);
    Heap_InitFreeBlock(start, size);
}

HeapBlock *Heap_FindBlock(u32 data) {
    HeapBlock *found = NULL;
    HeapBlock *block;
    s32 i;

    for (i = 0; i < HEAP_COUNT; i++) {
        for (block = Heap_DecodeBlock(gHeapStart[i]); block != NULL; block = Heap_NextBlock(block)) {
            if (block->used == 1 && block->data == data) {
                found = block;
                break;
            }
        }
    }
    return found;
}

HeapBlock *Heap_FindFreeFromHead(s32 heap, s32 size);

HeapBlock *Heap_SearchFromHead(s32 size, s32 heap) {
    HeapBlock *block = NULL;
    s32 i;

    if (heap != HEAP_ANY) {
        block = Heap_FindFreeFromHead(heap, size);
    } else {
        for (i = 0; i < HEAP_COUNT; i++) {
            block = Heap_FindFreeFromHead(i, size);
            if (block != NULL) {
                break;
            }
        }
    }
    return block;
}

HeapBlock *Heap_FindFreeFromHead(s32 heap, s32 size) {
    HeapBlock *found = NULL;
    HeapBlock *block;
#if defined(PORT_PS3)
    HeapBlock *start = Heap_DecodeBlock(gHeapStart[heap]);
    HeapBlock *end = Heap_DecodeBlock(gHeapEnd[heap]);

    for (block = start; block != NULL; block = Heap_NextBlock(block)) {
        if ((u8 *)block < (u8 *)start || (u8 *)block + sizeof(HeapBlock) > (u8 *)end) {
            extern void Port_StageTraceInt(const char *what, long value);
            Port_StageTraceInt("Heap: wild block", (long)(u32)Port_Addr(block));
            break;
        }
        if (block->magic != HEAP_MAGIC) {
            extern void Port_StageTraceInt(const char *what, long value);
            Port_StageTraceInt("Heap: bad magic at", (long)(u32)Port_Addr(block));
            Port_StageTraceInt("Heap: bad magic", (long)block->magic);
            Port_StageTraceInt("Heap: bad size", block->size);
            break;
        }
        if (block->used == 0 && block->size >= size) {
            found = block;
            break;
        }
    }
    return found;
#else
    for (block = Heap_DecodeBlock(gHeapStart[heap]); block != NULL; block = Heap_NextBlock(block)) {
        if (block->used == 0 && block->size >= size) {
            found = block;
            break;
        }
    }
    return found;
#endif
}

HeapBlock *Heap_FindFreeFromTail(s32 heap, s32 size);

HeapBlock *Heap_SearchFromTail(s32 size, s32 heap) {
    HeapBlock *block = NULL;
    s32 i;

    if (heap != HEAP_ANY) {
        block = Heap_FindFreeFromTail(heap, size);
    } else {
        for (i = HEAP_COUNT - 1; i >= 0; i--) {
            block = Heap_FindFreeFromTail(i, size);
            if (block != NULL) {
                break;
            }
        }
    }
    return block;
}

HeapBlock *Heap_FindFreeFromTail(s32 heap, s32 size) {
    HeapBlock *found = NULL;
    HeapBlock *block;

    for (block = Heap_PrevBlock(Heap_DecodeBlock(gHeapEnd[heap])); block != NULL; block = Heap_PrevBlock(block)) {
        if (block->used == 0 && block->size >= size) {
            found = block;
            break;
        }
    }
    return found;
}

HeapBlock *Heap_AllocBlock(s32 size, u32 align, s32 fromTail, s32 heap) {
    HeapBlock *block;
    HeapBlock *free;
    s32 need;

    if (size <= 0) {
        return NULL;
    }
    need = size + align + 0x24;
    if (fromTail == 0) {
        block = Heap_SearchFromHead(need, heap);
    } else {
        block = Heap_SearchFromTail(need, heap);
    }
    if (block == NULL) {
        return NULL;
    }
    if (block->dataSize - need > 0x80) {
        if (fromTail == 0) {
            need += Mem_Align4Pad((u32)block + need);
            Heap_InitFreeBlock((HeapBlock *)((u8 *)block + need), block->size - need);
        } else {
            free = block;
            need += Mem_Align4Rem((u32)block + (block->size - need));
            block = (HeapBlock *)((u8 *)block + (free->size - need));
            free->dataSize -= need;
            free->size -= need;
            *(s32 *)((u8 *)free + free->size - 4) = free->size;
        }
    } else {
        need = block->size;
    }
    Heap_InitUsedBlock(block, need, size, align, fromTail);
    return block;
}

void Heap_FreeBlock(HeapBlock *block) {
    HeapBlock *prev;
    HeapBlock *next;
    s32 merge = 0;

    Heap_InitFreeBlock(block, block->size);
    prev = Heap_PrevBlock(block);
    next = Heap_NextBlock(block);
    if (prev != NULL) {
        merge = prev->used == 0;
    }
    if (next != NULL && next->used == 0) {
        merge |= 2;
    }
    switch (merge) {
    case 0:
        break;
    case 1:
        prev->size += block->size;
        prev->dataSize += block->size;
        *(s32 *)((u8 *)prev + prev->size - 4) = prev->size;
        break;
    case 2:
        block->size += next->size;
        block->dataSize += next->size;
        *(s32 *)((u8 *)block + block->size - 4) = block->size;
        break;
    case 3:
        prev->size += block->size + next->size;
        prev->dataSize += block->size + next->size;
        *(s32 *)((u8 *)prev + prev->size - 4) = prev->size;
        break;
    }
}

void Heap_Init(void) {
    gHeapDebugValue = 0;
    gHeapDebugFlag = 0;
    gHeapDebugUnused = 0;
    Heap_Create();
}

void *Heap_Alloc(s32 size, u32 align, s32 fromTail, s32 heap) {
    HeapBlock *block = Heap_AllocBlock(size, align, fromTail, heap);
    void *data = NULL;

    if (block != NULL) {
#if defined(PORT_PS3)
        data = Port_Ptr(block->data);
#else
        data = (void *)block->data;
#endif
    }
#if defined(PORT_PS3)
    if (size > 0x100000) {
        extern void Port_StageTraceInt(const char *what, long value);
        Port_StageTraceInt("Heap_Alloc: size", size);
        Port_StageTraceInt("Heap_Alloc: blockAddr", block != NULL ? (long)Port_Addr(block) : -1);
        Port_StageTraceInt("Heap_Alloc: blockData", block != NULL ? (long)block->data : -1);
        Port_StageTraceInt("Heap_Alloc: retAddr", data != NULL ? (long)Port_Addr(data) : -1);
        Port_StageTraceInt("Heap_Alloc: heap0", (long)(u32)(uintptr_t)gHeapStart[0]);
        Port_StageTraceInt("Heap_Alloc: heap0end", (long)(u32)(uintptr_t)gHeapEnd[0]);
    }
    if (size == 0x7D0) {
        extern void Port_StageTraceInt(const char *what, long value);
        extern void Port_HeapCheck(const char *where);
        Port_StageTraceInt("Heap_Alloc 7D0: heap", heap);
        Port_StageTraceInt("Heap_Alloc 7D0: block", block != NULL ? (long)Port_Addr(block) : -1);
        if (block != NULL) {
            Port_StageTraceInt("Heap_Alloc 7D0: magic", (long)block->magic);
            Port_StageTraceInt("Heap_Alloc 7D0: used", block->used);
            Port_StageTraceInt("Heap_Alloc 7D0: size", block->size);
            Port_StageTraceInt("Heap_Alloc 7D0: dataSize", block->dataSize);
            Port_StageTraceInt("Heap_Alloc 7D0: data", (long)block->data);
        }
        Port_StageTraceInt("Heap_Alloc 7D0: ret", data != NULL ? (long)Port_Addr(data) : -1);
        Port_HeapCheck("Heap_Alloc 7D0: heap before alloc");
    }
#endif
    return data;
}

void Heap_Free(void *ptr) {
    HeapBlock *block;

#ifdef PORT
    {
        /* PC build: a block that is not the heap's (a large stage buffer, battle_load.c) goes back to the port */
        extern int Port_GameBigFree(unsigned addr);
        if (Port_GameBigFree((u32)ptr)) {
            return;
        }
    }
#endif
#if defined(PORT_PS3)
    block = Heap_FindBlock(Port_Addr(ptr));
#else
    block = Heap_FindBlock((u32)ptr);
#endif

    if (block == NULL) {
        Heap_ReportBadFree();
    }
#if defined(PORT_PS3)
    {
        extern void Port_DrawTouch(u32 addr, u32 size); /* gs_core.c: not while the list being drawn refers to it */
        Port_DrawTouch(Port_Addr(block), block->size);
    }
#endif
    Heap_FreeBlock(block);
}

void Heap_SetDebugValue(s32 value);
void Heap_SetDebugFlag(u8 flag);

void Heap_SetDebug(s32 value, u8 flag) {
    Heap_SetDebugValue(value);
    Heap_SetDebugFlag(flag);
}

void Heap_SetDebugValue(s32 value) {
    gHeapDebugValue = value;
}

void Heap_SetDebugFlag(u8 flag) {
    gHeapDebugFlag = flag;
}

/* Total bytes available in free blocks, across every heap. */
s32 Heap_GetFreeSize(void) {
    s32 total = 0;
    HeapBlock *block;
    s32 i;

    for (i = 0; i < HEAP_COUNT; i++) {
        for (block = Heap_DecodeBlock(gHeapStart[i]); block != NULL; block = Heap_NextBlock(block)) {
            if (block->used == 0) {
                total += block->dataSize;
            }
        }
    }
    return total;
}

/* Total bytes requested by live allocations, across every heap. */
s32 Heap_GetUsedSize(void) {
    s32 total = 0;
    HeapBlock *block;
    s32 i;

    for (i = 0; i < HEAP_COUNT; i++) {
        for (block = Heap_DecodeBlock(gHeapStart[i]); block != NULL; block = Heap_NextBlock(block)) {
            if (block->used == 1) {
                total += block->dataSize;
            }
        }
    }
    return total;
}

/* Size of the largest single free block. */
u32 Heap_GetLargestFree(void) {
    u32 largest = 0;
    HeapBlock *block;
    s32 i;

    for (i = 0; i < HEAP_COUNT; i++) {
        for (block = Heap_DecodeBlock(gHeapStart[i]); block != NULL; block = Heap_NextBlock(block)) {
            if (block->used == 0) {
                if (largest < (u32)block->dataSize) {
                    largest = block->dataSize;
                }
            }
        }
    }
    return largest;
}

s32 Heap_GetTotalSize(void) {
    return gHeapSize[0] + gHeapSize[1];
}

/* Called by Heap_Free for a pointer that is not a live block. The report itself was compiled out. */
void Heap_ReportBadFree(void) {
}

HeapBlock *Heap_GetStart(s32 heap) {
    return Heap_DecodeBlock(gHeapStart[heap]);
}

HeapBlock *Heap_GetEnd(s32 heap) {
    return Heap_DecodeBlock(gHeapEnd[heap]);
}

s32 Heap_GetSize(s32 heap) {
    return gHeapSize[heap];
}

#if defined(PORT_PS3)
/* Test harness: walks heap 0 and reports the first block whose header does not look like a live block. */
void Port_HeapCheck(const char *where) {
    extern void Port_StageTrace(const char *what);
    extern void Port_StageTraceInt(const char *what, long value);
    HeapBlock *start = Heap_DecodeBlock(gHeapStart[0]);
    HeapBlock *end = Heap_DecodeBlock(gHeapEnd[0]);
    HeapBlock *block = start;
    HeapBlock *prev = NULL;
    long n = 0;
    long freeSize = 0;

    Port_StageTrace(where);
    while (block != NULL && block != end) {
        if ((u8 *)block < (u8 *)start || (u8 *)block + sizeof(HeapBlock) > (u8 *)end) {
            Port_StageTraceInt("HeapCheck: outside at", (long)(u32)Port_Addr(block));
            if (prev != NULL) {
                Port_StageTraceInt("HeapCheck: after block", (long)(u32)Port_Addr(prev));
                Port_StageTraceInt("HeapCheck: prev used", prev->used);
                Port_StageTraceInt("HeapCheck: prev size", prev->size);
                Port_StageTraceInt("HeapCheck: prev dataSize", prev->dataSize);
            }
            return;
        }
        if (block->magic != HEAP_MAGIC) {
            Port_StageTraceInt("HeapCheck: bad magic at", (long)(u32)Port_Addr(block));
            Port_StageTraceInt("HeapCheck: magic", (long)block->magic);
            Port_StageTraceInt("HeapCheck: used", block->used);
            Port_StageTraceInt("HeapCheck: size", block->size);
            if (prev != NULL) {
                Port_StageTraceInt("HeapCheck: after block", (long)(u32)Port_Addr(prev));
                Port_StageTraceInt("HeapCheck: prev used", prev->used);
                Port_StageTraceInt("HeapCheck: prev size", prev->size);
                Port_StageTraceInt("HeapCheck: prev dataSize", prev->dataSize);
            }
            return;
        }
        if (block->size <= 0 || (u8 *)block + block->size > (u8 *)end) {
            Port_StageTraceInt("HeapCheck: bad size at", (long)(u32)Port_Addr(block));
            Port_StageTraceInt("HeapCheck: used", block->used);
            Port_StageTraceInt("HeapCheck: size", block->size);
            Port_StageTraceInt("HeapCheck: dataSize", block->dataSize);
            return;
        }
        if (block->used == 0) {
            freeSize += block->dataSize;
        }
        prev = block;
        block = (HeapBlock *)((u8 *)block + block->size);
        n++;
    }
    Port_StageTraceInt("HeapCheck: blocks", n);
    Port_StageTraceInt("HeapCheck: free", freeSize);
}
#endif

s32 Heap_GetUnk70(s32 heap) {
    return gHeapUnk70[heap];
}

s32 Heap_GetUnk78(s32 heap) {
    return gHeapUnk78[heap];
}
