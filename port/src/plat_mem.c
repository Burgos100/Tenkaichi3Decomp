/*
 * Memory of the PC build.
 *
 * The game was written for a machine with 32 MB at fixed addresses and it stores pointers in 32-bit fields, so the
 * 32-bit PC build gives it memory at PS2 addresses:
 *   0x003BE730..0x02000000  the game heap. The game takes it with ONE malloc at start-up (Heap_Create,
 *                           0x1EFB000 minus the end of the menu overlay); Port_Malloc returns the address the
 *                           PS2's malloc returns (0x3BE730, read from a save state), so heap pointers have the
 *                           same values as on the console and memory can be compared with an emulator dump.
 *   0x10000000, 0x12000000  hardware registers (timers, DMA, GS): plain memory here, so reads give what was last
 *                           written (0 at start: "transfer finished").
 *   0x70000000              the 16 KB scratchpad.
 */
#include "port_host.h"
#include "port_addr.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(PORT_PS3)
#include <unistd.h>
#include "ps3_config.h"
extern void Port_BootLog(const char *msg); /* ps3compat.c: a line in USRDIR/bootlog.txt */
#define PORT_BOOT_LOG(msg) Port_BootLog(msg)
#else
#define PORT_BOOT_LOG(msg) ((void)0)
#endif

#define HEAP_BASE 0x003BE000u  /* page that holds the first address */
#define HEAP_FIRST 0x003BE730u /* what the PS2's malloc returns for the game heap (gHeapStart in a PCSX2 save state) */
#define HEAP_END 0x02000000u

static uint32_t sHeapNext = HEAP_FIRST, sHeapEnd = HEAP_END;

/* Where the port's own region (Port_LowAlloc) is, and where its next block starts. Declared at the top so
   the platform branches that are written earlier (PS3's Port_GameEnter and Port_MapMemory) can use them. */
PORT_HOST static uint8_t *sLowArena = NULL; /* where the region is: fixed once it is taken, not game state */
static uint8_t *sLowNext;

/* The 64-bit builds (the game's pointers 4 bytes wide, ptr32.py) keep the port's blocks for the game in a region of
   their own (Port_LowAlloc); the 32-bit build uses the C library's. */
#if defined(__x86_64__) || defined(__APPLE__) || defined(PORT_PS3)
#define PORT_LOW_REGION 1
#else
#define PORT_LOW_REGION 0
#endif

/* How far the start got, for the crash report (plat_crash.c). */
const char *volatile gPortStage = "starting";

/* Where the game's own part of its stack ends (the stack the game's main() runs on). Saving and restoring the
   game's state covers the stack up to here. On Linux the thread library's own data for the thread lies above it
   (its control block and thread-local variables, the C library's per-thread memory cache among them), which a
   restore must leave alone. */
static uint8_t *sGameStackTop;

#ifdef _WIN32
#include <direct.h> /* chdir */
/* ------------------------------------------------------------------------------------------------------ Windows
   The same needs, with Windows' means (the 64-bit build only; its pointers are 4 bytes wide, see ptr32.py):
     - the program is linked at 0x20000000 and not relocated (port/tools/link.py);
     - the hardware-register areas and the scratchpad are reserved at their PS2 addresses, which a 64-bit Windows
       process leaves free;
     - the game heap: at its PS2 address if that is free, else anywhere below 2 GB. A Windows process has its first
       stack and heap in that low area, so the PS2 address is often taken; nothing in the game depends on it (only
       comparing memory with a console dump does), and Port_Malloc just starts from wherever the region is;
     - the game's stack: if the process's own stack is above 4 GB, main() runs on a stack reserved low. */
#include <windows.h>

/* Reserves `size` bytes somewhere between 0x30000000 and 2 GB (clear of the program at 0x20000000). */
static void *low_alloc(size_t size) {
    uintptr_t addr = 0x30000000u;
    MEMORY_BASIC_INFORMATION mbi;

    size = (size + 0xFFFF) & ~(size_t)0xFFFF;
    while (addr < 0x7F000000u && VirtualQuery((void *)addr, &mbi, sizeof(mbi)) != 0) {
        uintptr_t base = ((uintptr_t)mbi.BaseAddress + 0xFFFF) & ~(uintptr_t)0xFFFF;
        uintptr_t end = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
        if (mbi.State == MEM_FREE && base + size <= end && base + size <= 0x7F000000u) {
            void *p = VirtualAlloc((void *)base, size, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE); /* (the heap may land here) */
            if (p != NULL) {
                return p;
            }
        }
        addr = end > addr ? end : addr + 0x10000;
    }
    return NULL;
}

static void map(uint32_t addr, uint32_t size, const char *what) {
    uint32_t base = addr & ~0xFFFFu; /* reservations start on 64 KB boundaries */

    if (VirtualAlloc((void *)(uintptr_t)base, size + (addr - base), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) != (void *)(uintptr_t)base) {
        fprintf(stderr, "bt3: cannot reserve %s at 0x%08X (error %lu)\n", what, addr, (unsigned long)GetLastError());
        exit(2);
    }
}

static void map_heap(void) {
    uint32_t base = HEAP_BASE & ~0xFFFFu;
    /* (write tracking: gs/state.c asks which of the heap's pages were written; costs nothing until it does) */
    uint8_t *p = VirtualAlloc((void *)(uintptr_t)base, HEAP_END - base, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);

    if (p != NULL) {
        return; /* at the PS2's address */
    }
    p = low_alloc(HEAP_END - HEAP_BASE);
    if (p == NULL) {
        fprintf(stderr, "bt3: no room for the game heap (%u MB) below 2 GB\n", (HEAP_END - HEAP_BASE) >> 20);
        exit(2);
    }
    sHeapNext = (uint32_t)(uintptr_t)p + (HEAP_FIRST - HEAP_BASE);
    sHeapEnd = (uint32_t)(uintptr_t)p + (HEAP_END - HEAP_BASE);
}

/* The same search, reserving the address range only (the region of Port_LowAlloc commits its pages as it grows). */
static void *low_reserve(size_t size) {
    uintptr_t addr = 0x30000000u;
    MEMORY_BASIC_INFORMATION mbi;

    size = (size + 0xFFFF) & ~(size_t)0xFFFF;
    while (addr < 0x7F000000u && VirtualQuery((void *)addr, &mbi, sizeof(mbi)) != 0) {
        uintptr_t base = ((uintptr_t)mbi.BaseAddress + 0xFFFF) & ~(uintptr_t)0xFFFF;
        uintptr_t end = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
        if (mbi.State == MEM_FREE && base + size <= end && base + size <= 0x7F000000u) {
            void *p = VirtualAlloc((void *)base, size, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_READWRITE);
            if (p != NULL) {
                return p;
            }
        }
        addr = end > addr ? end : addr + 0x10000;
    }
    return NULL;
}

extern int __real_main(int argc, char **argv);
extern void Port_CallOnStack(void (*fn)(void), void *top);
PORT_HOST static int sArgc = 0, sResult = 0; /* (the process's own arguments: an address on its stack, not game state) */
PORT_HOST static char **sArgv = NULL;

/* fn() with the stack pointer at `top` (Windows x64 calling convention: fn in rcx, top in rdx). */
__asm__(".text\n.globl Port_CallOnStack\nPort_CallOnStack:\n"
        "    pushq %rbp\n    movq %rsp, %rbp\n    movq %rdx, %rsp\n    subq $32, %rsp\n    callq *%rcx\n"
        "    movq %rbp, %rsp\n    popq %rbp\n    retq\n");

static void game_main(void) {
    sResult = __real_main(sArgc, sArgv);
}

int __wrap_main(int argc, char **argv) {
    enum { STACK_SIZE = 0x01000000 };
    NT_TIB *tib = (NT_TIB *)NtCurrentTeb();
    void **dealloc = (void **)((uint8_t *)tib + 0x1478); /* TEB.DeallocationStack */
    void *base = tib->StackBase, *limit = tib->StackLimit, *old = *dealloc;
    uint8_t *stack;

    sArgc = argc;
    sArgv = argv;
    if (getenv("BT3_SIGN_TEST") != NULL) { /* testing the build key's signature (gs/net_match.c): prints and ends */
        extern int Match_SignTest(void);
        return Match_SignTest();
    }
    if (getenv("BT3_CRASH_TEST") != NULL) { /* testing the crash report */
        *(volatile int *)(uintptr_t)8 = 0;
    }
    if (getenv("BT3_STACK_TEST") != NULL) { /* testing the move to a low stack where the process's own is low already */
        tib = (NT_TIB *)NtCurrentTeb();
    } else
    if ((uintptr_t)&stack < 0xFFF00000u) {
        sGameStackTop = (uint8_t *)__builtin_frame_address(0);
        gPortStage = "the game is running (on the process's own stack)";
        return __real_main(argc, argv); /* the process's own stack is low already */
    }
    gPortStage = "moving to a stack below 4 GB";
    stack = low_alloc(STACK_SIZE);
    if (stack == NULL) {
        fprintf(stderr, "bt3: no room for the game's stack below 2 GB\n");
        return 2;
    }
    tib->StackBase = stack + STACK_SIZE; /* the system checks these on exceptions and when the stack grows */
    tib->StackLimit = stack;
    *dealloc = stack;
    sGameStackTop = stack + STACK_SIZE;
    gPortStage = "the game is running (on a stack of its own below 4 GB)";
    Port_CallOnStack(game_main, stack + STACK_SIZE);
    tib->StackBase = base;
    tib->StackLimit = limit;
    *dealloc = old;
    return sResult;
}

#elif defined(__APPLE__)
/* -------------------------------------------------------------------------------------------------------- macOS
   The same regions, in the window of the game's addresses (port_addr.h): each at W + its PS2 address. The program
   itself starts 0x20000000 into the window (port/tools/link.py), its globals are game addresses like the rest.
     - pages are 16 KB on Apple Silicon: a region starts on the page that holds its first address;
     - mmap is given the address as a hint (no MAP_FIXED, which would replace whatever is there): macOS takes the
       hint when the range is free, and anything else is reported;
     - the game's main() runs on a stack in the window (the game stores addresses of its locals), on the main
       thread.
   The entry point of the program is __wrap_main (link.py: ld64 has no --wrap; the game's main() is called by
   name). */
#include <crt_externs.h>
#include <mach-o/dyld.h>
#include <spawn.h>
#include <sys/mman.h>
#include <unistd.h>

/* The window's base for the game's code (port/tools/macwin/macwin.cpp loads it in every function). */
void *Port_Window = (char *)&_mh_execute_header - 0x20000000u;

/* The window starts on a 4 GB boundary (link.py places the program at 1 TB + 0x20000000), so that the low 32 bits of
   any address in it ARE the game address, as on Linux, where the two are equal: the game passes addresses as
   integers and integers as addresses through its function pointers (a task's argument is a `void *` to some and a
   character number to others), and those keep their 4 bytes. The system moves programs by a random amount at
   start (ASLR); when it has, the program starts itself again in the same process with that switched off, as a
   debugger does. */
#define _POSIX_SPAWN_DISABLE_ASLR 0x0100
static void window_aligned(void) {
    char path[4096];
    uint32_t size = sizeof(path);
    posix_spawnattr_t attr;

    if ((PORT_WINDOW & 0xFFFFFFFFu) == 0) {
        unsetenv("BT3_NO_ASLR");
        return;
    }
    if (getenv("BT3_NO_ASLR") == NULL && _NSGetExecutablePath(path, &size) == 0 && posix_spawnattr_init(&attr) == 0) {
        setenv("BT3_NO_ASLR", "1", 1);
        posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETEXEC | _POSIX_SPAWN_DISABLE_ASLR);
        posix_spawn(NULL, path, NULL, &attr, *_NSGetArgv(), *_NSGetEnviron()); /* (returns only on failure) */
    }
    fprintf(stderr, "bt3: the program was not loaded at the address it needs (window at %p) and could not be started again there\n",
            (void *)PORT_WINDOW);
    exit(4);
}

static void *map_at(uint32_t addr, uint32_t size) {
    uintptr_t page = (uintptr_t)getpagesize(), at = (PORT_WINDOW + addr) & ~(page - 1);
    size_t n = (size_t)((PORT_WINDOW + addr + size - at + page - 1) & ~(page - 1));
    void *p = mmap((void *)at, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);

    if (p != (void *)at) {
        if (p != MAP_FAILED) {
            munmap(p, n);
        }
        return NULL;
    }
    return p;
}

static void map(uint32_t addr, uint32_t size, const char *what) {
    if (map_at(addr, size) == NULL) {
        fprintf(stderr, "bt3: cannot map %s at window + 0x%08X\n", what, addr);
        exit(2);
    }
}

static void map_heap(void) {
    map(HEAP_BASE, HEAP_END - HEAP_BASE, "the game heap");
}

#define STACK_BASE 0x02000000u
#define STACK_SIZE 0x01000000u
extern int main(int argc, char **argv);
extern void Port_CallOnStack(void (*fn)(void), void *top);
PORT_HOST static int sArgc = 0, sResult = 0; /* (the process's own arguments: an address on its stack, not game state) */
PORT_HOST static char **sArgv = NULL;

/* fn() with the stack pointer at `top`. The game runs on the main thread (Cocoa, and so SDL's windows and events,
   work there only), on a stack in the window. */
__asm__(".text\n.globl _Port_CallOnStack\n.p2align 2\n_Port_CallOnStack:\n"
        "    stp x29, x30, [sp, #-16]!\n    mov x29, sp\n    mov sp, x1\n    blr x0\n"
        "    mov sp, x29\n    ldp x29, x30, [sp], #16\n    ret\n");

static void game_main(void) {
    sResult = main(sArgc, sArgv);
}

int __wrap_main(int argc, char **argv) {
    sArgc = argc;
    sArgv = argv;
    sGameStackTop = (uint8_t *)Port_Ptr(STACK_BASE + STACK_SIZE);
    gPortStage = "the game is running (on its stack in the window)";
    Port_CallOnStack(game_main, sGameStackTop);
    return sResult;
}

#elif defined(PORT_PS3)
/* -------------------------------------------------------------------------------------------------------- PS3
   The standard PSL1GHT ELF layout owns the PPU mappings. PS2 guest-address windows use BSS backing (ps3memory.c);
   the game still runs on its own 16 MB stack through Port_Ptr. */
#define STACK_BASE 0x02000000u
#define STACK_SIZE 0x01000000u
extern int __real_main(int argc, char **argv);
extern void Port_CallOnStack(void (*fn)(void), void *top);
PORT_HOST static int sArgc = 0, sResult = 0;

/* fn() with the stack pointer at `top`. r3 = fn's descriptor (code address, then the TOC), r4 = top. */
__asm__(
        ".text\n.align 5\n.globl Port_CallOnStack\nPort_CallOnStack:\n"
        "    mflr 0\n"
        "    stdu 1, -64(1)\n"
        "    std 0, 16(1)\n"                 /* the caller's lr */
        "    std 31, 24(1)\n"                /* (r31 carries our own stack across the call) */
        "    std 2, 32(1)\n"                 /* the caller's TOC */
        "    mr 31, 1\n"
        "    mr 1, 4\n"                      /* the game's stack */
        "    ld 12, 0(3)\n"
        "    ld 2, 8(3)\n"
        "    mtctr 12\n"
        "    bctrl\n"
        "    ld 2, 32(31)\n"
        "    ld 31, 24(31)\n"
        "    mr 1, 31\n"
        "    ld 0, 16(1)\n"
        "    mtlr 0\n"
        "    addi 1, 1, 64\n"
        "    blr\n");

static void game_main(void) {
#ifdef PORT_PS3_FPU
    __asm__ volatile("mtfsb1 31"); /* the PS2's float unit rounds toward zero */
#endif
    sResult = __real_main(sArgc, NULL);
}

/* Called from port/ps3/main_ps3.c (the crt's main): moves over to the game's stack and runs the game. */
int Port_GameEnter(int argc, char **argv) {
    sArgc = argc;
    sGameStackTop = (uint8_t *)Port_Ptr(STACK_BASE + STACK_SIZE);
    gPortStage = "the game is running (on its mapped PPU stack)";
    Port_CallOnStack(game_main, sGameStackTop);
    return sResult;
}

/* Nothing to map: the sections are at their addresses already (lv2_bt3.x). */
static void map_heap(void) {}

static void low_region_take(void) {
    extern uint8_t *Port_Ps3LowArena(void);
    sLowArena = Port_Ps3LowArena();
    sLowNext = sLowArena;
}

#else
/* -------------------------------------------------------------------------------------------------------- Linux */
#include <sys/mman.h>
#include <unistd.h>

static void map(uint32_t addr, uint32_t size, const char *what) {
    void *p = mmap((void *)(uintptr_t)addr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
                   -1, 0);

    if (p != (void *)(uintptr_t)addr) {
        fprintf(stderr, "bt3: cannot map %s at 0x%08X\n", what, addr);
        exit(2);
    }
}

static void map_heap(void) {
    map(HEAP_BASE, HEAP_END - HEAP_BASE, "the game heap");
}

#ifdef __x86_64__
/* The 64-bit build: the game's pointers are still 4 bytes wide (port/tools/ptr32.py), so everything the game can
   point at has to lie below 4 GB.
     - the program itself: linked at 0x20000000 (port/tools/link.py), clear of the regions above;
     - the C library's heap: kept in the break area that follows the program (no mmap, one arena), because
       handles the port gives to the game (files, sound players) come from it;
     - the stack of the thread that runs the game: the game stores addresses of local variables, so its main()
       runs on a thread whose stack is mapped right above the heap (the process's own stack is far above 4 GB).
       Below the program at 0x20000000 on purpose: the C library's own heap starts at a random place in the
       gigabyte ABOVE the program, and a fixed address there (this stack used to be at 0x60000000) is sometimes
       taken, which stopped the program at start now and then. */
#include <malloc.h>
#include <pthread.h>
#define STACK_BASE 0x02000000u
#define STACK_SIZE 0x01000000u
extern int __real_main(int argc, char **argv);
PORT_HOST static int sArgc = 0, sResult = 0; /* (the process's own arguments: an address on its stack, not game state) */
PORT_HOST static char **sArgv = NULL;

/* Where the game's own part of the thread's stack ends: above this frame lie the thread library's own data for
   the thread (its control block and thread-local variables are at the top of the stack it was given, among them
   the C library's per-thread memory cache). Saving and restoring the game's state must leave those alone. */
static void *game_thread(void *arg) {
    (void)arg;
    sGameStackTop = (uint8_t *)__builtin_frame_address(0);
    sResult = __real_main(sArgc, sArgv);
    return NULL;
}

int __wrap_main(int argc, char **argv) {
    pthread_attr_t attr;
    pthread_t th;

    sArgc = argc;
    sArgv = argv;
    if (getenv("BT3_SIGN_TEST") != NULL) { /* testing the build key's signature (gs/net_match.c): prints and ends */
        extern int Match_SignTest(void);
        return Match_SignTest();
    }
    pthread_attr_init(&attr);
    pthread_attr_setstack(&attr, (void *)(uintptr_t)STACK_BASE, STACK_SIZE);
    if (pthread_create(&th, &attr, game_thread, NULL) != 0) {
        fprintf(stderr, "bt3: cannot start the game thread\n");
        return 2;
    }
    pthread_join(th, NULL);
    return sResult;
}
#endif
#endif

/* ---- The game's own data, fetched from the user's disc (release builds).
   A program made by port/tools/strip_data.py has the data tables of the game's two programs and the VU1
   microprograms set to zero, and a list next to it (<program>.dat) of where each run of bytes comes from: the
   user's SLUS_216.78 (as a flat image from 0x100000) or BIN/DBZP.BIN. This copies them in before anything else
   runs. A program without that list still has the data linked in (the developer's build) and nothing happens. */
#define ROM_BASE 0x100000u
#define ROM_END 0x2FF180u

/* Set to 1 in the file by strip_data.py: this program does not work without its list. (2, not 0: it has to be in
   the file, not in the zero-filled part of memory.) */
#if defined(PORT_PS3)
volatile uint32_t gPortDataStripped = 1; /* PS3 uses a user-disc data list, like a stripped PC release. */
#else
volatile uint32_t gPortDataStripped = 2;
#endif

static uint8_t *read_file(const char *path, size_t *size) {
    FILE *fp = fopen(path, "rb");
    uint8_t *buf;
    long n;

    if (fp == NULL) {
        return NULL;
    }
    fseek(fp, 0, SEEK_END);
    n = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    buf = malloc((size_t)n + 1);
    if (buf == NULL || fread(buf, 1, (size_t)n, fp) != (size_t)n) {
        fclose(fp);
        free(buf);
        return NULL;
    }
    fclose(fp);
    *size = (size_t)n;
    return buf;
}

static void data_fail(const char *what, const char *path) {
#if defined(PORT_PS3)
    {
        char line[256];
        snprintf(line, sizeof(line), "data_fail: %s%s%s", what, path != NULL ? ": " : "",
                 path != NULL ? path : "");
        Port_BootLog(line);
    }
#endif
    fprintf(stderr, "bt3: %s%s%s\n     The game's data comes from your own disc image; run the setup (Tenkaichi3Decomp-setup) to unpack it.\n", what,
            path != NULL ? ": " : "", path != NULL ? path : "");
    exit(2);
}

/* The PS2 disc ELF and the .dat manifest are little-endian; the PPU is big-endian. */
static uint16_t data_le16(const uint8_t *p) {
    return (uint16_t)p[0] | (uint16_t)p[1] << 8;
}

static uint32_t data_le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t data_le64(const uint8_t *p) {
    return (uint64_t)data_le32(p) | (uint64_t)data_le32(p + 4) << 32;
}

static void Port_LoadGameData(void) {
    char exe[1024], path[1200], log[1400];
    extern const char *Port_DiscRoot(void); /* plat_file.c: <root>/disc, or <root> for the disc tree itself */
    const char *disc = Port_DiscRoot();
    uint8_t *list, *elf, *src[2] = {NULL, NULL};
    size_t listSize = 0, elfSize = 0, srcSize[2] = {0, 0};
    uint64_t hash = 0xCBF29CE484222325ull, want;
    uint32_t count, i, k;
#ifdef _WIN32
    long n = (long)GetModuleFileNameA(NULL, exe, sizeof(exe) - 1);
#elif defined(__APPLE__)
    uint32_t exeSize = sizeof(exe) - 1;
    long n = _NSGetExecutablePath(exe, &exeSize) == 0 ? (long)strlen(exe) : -1;
#elif defined(PORT_PS3)
    /* EBOOT.BIN and its data manifest are installed together in USRDIR. */
    snprintf(exe, sizeof(exe), "%s", PS3_EBOOT_PATH);
    long n = (long)strlen(exe);
#else
    long n = (long)readlink("/proc/self/exe", exe, sizeof(exe) - 1);
#endif

    if (n <= 0 || n >= (long)sizeof(exe) - 1) {
        return;
    }
    exe[n] = '\0';
    snprintf(log, sizeof(log), "Port_LoadGameData: exe=%s", exe);
    PORT_BOOT_LOG(log);
    snprintf(log, sizeof(log), "Port_LoadGameData: disc=%s", disc);
    PORT_BOOT_LOG(log);
    if (gPortDataStripped == 1 && getenv("BT3_DATA") == NULL) {
        /* A release program started from another folder (a double click, a shortcut): its data, saves and
           settings are next to it. If there is no gamedata here but there is next to the program, work there. */
        char dir[1024], probe[1200];
        char *slash;
        FILE *here = fopen("gamedata/disc/SLUS_216.78", "rb");
        if (here != NULL) {
            fclose(here);
        } else {
            snprintf(dir, sizeof(dir), "%s", exe);
            slash = strrchr(dir, '/');
#ifdef _WIN32
            if (strrchr(dir, '\\') > slash) {
                slash = strrchr(dir, '\\');
            }
#endif
            if (slash != NULL) {
                *slash = '\0';
                snprintf(probe, sizeof(probe), "%s/gamedata/disc/SLUS_216.78", dir);
                here = fopen(probe, "rb");
                if (here != NULL) {
                    fclose(here);
                    if (chdir(dir) != 0) {
                    }
                }
            }
        }
    }
    if (n > 4 && (strcmp(exe + n - 4, ".exe") == 0 || strcmp(exe + n - 4, ".EXE") == 0)) {
        exe[n - 4] = '\0'; /* Name.exe keeps its list in Name.dat */
    }
    snprintf(path, sizeof(path), "%s.dat", exe);
    snprintf(log, sizeof(log), "Port_LoadGameData: list=%s", path);
    PORT_BOOT_LOG(log);
    list = read_file(path, &listSize);
    if (list == NULL) {
        PORT_BOOT_LOG("Port_LoadGameData: no list file");
        if (gPortDataStripped == 1) {
            data_fail("this program needs the file that came with it", path);
        }
        return; /* no list: the data is linked in */
    }
    if (listSize < 16 || memcmp(list, "BT3D", 4) != 0) {
        data_fail("damaged file", path);
    }
    PORT_BOOT_LOG("Port_LoadGameData: list ok");
    count = data_le32(list + 4);
    want = data_le64(list + 8);
    if ((size_t)count > (listSize - 16) / 16) {
        data_fail("damaged file", path);
    }
    snprintf(path, sizeof(path), "%s/SLUS_216.78", disc);
    elf = read_file(path, &elfSize);
    if (elf == NULL || elfSize < 0x34 || memcmp(elf, "\177ELF", 4) != 0) {
        data_fail("the game's program was not found", path);
    }
    {   /* the loaded sections as one image from 0x100000 */
        uint32_t shoff;
        uint16_t shentsize, shnum;
        shoff = data_le32(elf + 0x20);
        shentsize = data_le16(elf + 0x2E);
        shnum = data_le16(elf + 0x30);
        if (shentsize < 24 || (size_t)shoff > elfSize || (size_t)shnum > (elfSize - shoff) / shentsize) {
            data_fail("damaged game executable (section table)", path);
        }
        srcSize[0] = ROM_END - ROM_BASE;
        src[0] = calloc(1, srcSize[0]);
        if (src[0] == NULL) {
            data_fail("not enough memory for the game executable image", path);
        }
        for (i = 0; i < shnum; i++) {
            uint32_t sh[6];
            size_t shAt = (size_t)shoff + (size_t)i * shentsize;
            unsigned j;
            for (j = 0; j < 6; j++) {
                sh[j] = data_le32(elf + shAt + j * 4);
            }
            if ((sh[2] & 2) && sh[1] != 8 && sh[5] != 0 && sh[3] >= ROM_BASE && sh[3] + sh[5] <= ROM_END &&
                (size_t)sh[4] + sh[5] <= elfSize) {
                memcpy(src[0] + (sh[3] - ROM_BASE), elf + sh[4], sh[5]);
            }
        }
        free(elf);
    }
    snprintf(path, sizeof(path), "%s/BIN/DBZP.BIN", disc);
    src[1] = read_file(path, &srcSize[1]);
    if (src[1] == NULL) {
        data_fail("the game's menu program was not found", path);
    }
    PORT_BOOT_LOG("Port_LoadGameData: disc files ok");
    for (i = 0; i < count; i++) {
        uint32_t r[4]; /* address in this program, source, offset in it, length */
        const uint8_t *from;
        { const uint8_t *record = list + 16 + (size_t)i * 16;
          r[0] = data_le32(record); r[1] = data_le32(record + 4);
          r[2] = data_le32(record + 8); r[3] = data_le32(record + 12); }
#if defined(PORT_PS3)
        uint32_t width = r[1] >> 8; /* the table's element size (port/tools/ps3dat.py) */
        r[1] &= 0xFF;
#endif
        if (r[1] > 1 || (size_t)r[2] > srcSize[r[1]] || (size_t)r[3] > srcSize[r[1]] - r[2]) {
            data_fail("damaged file (list of the game's data)", NULL);
        }
        from = src[r[1]] + r[2];
        memcpy(Port_Ptr(r[0]), from, r[3]);
#if defined(PORT_PS3)
        /* The disc data is little-endian; the PPU is big-endian. Each element is reversed at its own size (bytes and
           strings not at all). */
        if (width > 1) {
            uint8_t *d = (uint8_t *)Port_Ptr(r[0]);
            uint32_t at, j;
            for (at = 0; at + width <= r[3]; at += width) {
                for (j = 0; j < width / 2; j++) {
                    uint8_t t = d[at + j];
                    d[at + j] = d[at + width - 1 - j];
                    d[at + width - 1 - j] = t;
                }
            }
        }
#endif
        for (k = 0; k < r[3]; k++) {
            hash = (hash ^ from[k]) * 0x100000001B3ull;
        }
    }
    free(src[0]);
    free(src[1]);
    free(list);
    if (hash != want) {
        data_fail("the game's programs in your game data are not the unmodified USA release (SLUS-21678)", NULL);
    }
    PORT_BOOT_LOG("Port_LoadGameData: done");
}

#if PORT_LOW_REGION
/* (between the GS registers at 0x12000000 and the program at 0x20000000: see the note at STACK_BASE) */
#define LOW_ARENA_BASE 0x13000000u
#if defined(PORT_PS3)
#define LOW_ARENA_SIZE 0x03000000u /* 48 MB ceiling for the PS3 build */
#else
#define LOW_ARENA_SIZE 0x0C000000u /* address space only: pages are taken as they are first used */
#endif
enum { LOW_SIZES = 256 };
#ifdef _WIN32
PORT_HOST static uint8_t *sLowCommitted = NULL; /* how far the region's pages are committed (never given back) */
#endif
static struct { uint64_t size; void *head; } sLowList[LOW_SIZES];
static int sLowSizes;
static volatile int sLowLock;
#endif

/* For saving and restoring the game's state (port/src/gs/state.c): the port's own memory that belongs to it. The
   blocks of Port_LowAlloc hold what the game was handed by address (file handles, sound buffers), and the
   allocator's own variables say which of them are in use. Also where the game thread's stack ends. */
uint32_t Port_LowRegionSize(void) {
#if PORT_LOW_REGION
    return LOW_ARENA_SIZE;
#else
    return 0;
#endif
}

void *Port_LowAlloc(size_t size);
void Port_LowFree(void *addr);

/* A large block for the game that does not come out of its own heap (28 MB, sized for the console): the buffer of
   a stage larger than the disc's (battle_load.c). From the port's region, which is below 4 GB (the game's
   pointers are 32 bits) and is part of every saved state. As an address, not a pointer: the game's files are
   compiled with 32-bit pointers and must not be handed a host function's pointer result. 0: not available
   (the 32-bit program, whose blocks are the C library's and cannot be told from the heap's by address). */
unsigned Port_GameBigAlloc(int size) {
#if PORT_LOW_REGION
    return Port_Addr(Port_LowAlloc((size_t)size));
#else
    (void)size;
    return 0;
#endif
}

/* 1 if `addr` was such a block (it is given back); 0: it is the game heap's (Heap_Free goes on). */
int Port_GameBigFree(unsigned addr) {
#if PORT_LOW_REGION
    if (sLowArena != NULL && addr >= Port_Addr(sLowArena) && addr - Port_Addr(sLowArena) < LOW_ARENA_SIZE) {
#if defined(PORT_PS3)
        extern void Gs_RenderIdle(void); /* gs/gs_core.c: the list being drawn may refer to it */
        Gs_RenderIdle();
#endif
        Port_LowFree(Port_Ptr(addr));
        return 1;
    }
#else
    (void)addr;
#endif
    return 0;
}

int Port_StateExtra(void **p, size_t *n, int max) {
    int k = 0;
#if PORT_LOW_REGION
    if (max >= 4 && sLowArena != NULL) {
        p[k] = &sLowNext; n[k++] = sizeof(sLowNext);
        p[k] = sLowList; n[k++] = sizeof(sLowList);
        p[k] = &sLowSizes; n[k++] = sizeof(sLowSizes);
        p[k] = sLowArena; n[k++] = (size_t)(sLowNext - sLowArena);
    }
#else
    (void)p; (void)n; (void)max;
#endif
    return k;
}
uint8_t *Port_GameStackTop(void) {
#if PORT_LOW_REGION
    return sGameStackTop;
#else
    return NULL;
#endif
}

/* Where the game's heap is in this process (at its PS2 address unless that was taken) and how large. */
void Port_HeapRegion(uint8_t **base, uint32_t *size) {
    *base = (uint8_t *)Port_Ptr(sHeapEnd - (HEAP_END - HEAP_BASE));
    *size = HEAP_END - HEAP_BASE;
}

#if PORT_LOW_REGION
static void low_region_take(void);
#endif
__attribute__((constructor)) static void Port_MapMemory(void) {
#if defined(PORT_PS3)
    Port_BootLog("Port_MapMemory enter");
    /* The PSL1GHT crt may run this before main_ps3.c sets BT3_DATA. Set the installed tree here as well, so
       Port_LoadGameData and the cached disc root see the same path on the console as they do in RPCS3. */
    if (getenv("BT3_DATA") == NULL) {
        setenv("BT3_DATA", PS3_DATA_ROOT, 1);
        setenv("BT3_DISC", PS3_DATA_ROOT, 1);
    }
#endif
#ifdef _WIN32
    /* The program only works at the address it was linked for (the game's pointers are 4 bytes and absolute). It
       carries no relocation table, so Windows has to load it there; should it be somewhere else all the same (a
       system set to move every program, "Mandatory ASLR", moved builds that still had the table: a crash at the
       first write, before anything was printed), say so instead of crashing. */
    if ((uintptr_t)GetModuleHandleA(NULL) != 0x20000000u) {
        static const char msg[] = "Tenkaichi3Decomp was loaded at a different address than the one it needs (0x20000000) and cannot run.\n"
                                  "If \"Force randomization for images (Mandatory ASLR)\" is switched on in Windows Security > App & browser "
                                  "control > Exploit protection, switch it off for this program.\n";
        HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
        DWORD done;
        if (err != NULL && err != INVALID_HANDLE_VALUE) {
            WriteFile(err, msg, sizeof(msg) - 1, &done, NULL);
        } else {
            MessageBoxA(NULL, msg, "Tenkaichi3Decomp", MB_OK | MB_ICONERROR);
        }
        ExitProcess(4);
    }
#endif
#if defined(__APPLE__)
    window_aligned();
#endif
    gPortStage = "reading the game's programs from gamedata";
    Port_LoadGameData();
    gPortStage = "reserving the game's memory";
#if defined(PORT_PS3)
    /* PS2-visible windows are translated to BSS backing by Port_Ptr; the low arena stays 48 MB. */
    extern uint8_t *Port_Ps3LowArena(void);
    sLowArena = Port_Ps3LowArena();
    sLowNext = sLowArena;
#elif defined(__APPLE__)
    map(STACK_BASE, STACK_SIZE, "the game thread's stack");
    low_region_take(); /* the region of Port_LowAlloc, now (see there) */
#elif defined(__x86_64__) && !defined(_WIN32)
    mallopt(M_MMAP_MAX, 0);
    mallopt(M_ARENA_MAX, 1);
    map(STACK_BASE, STACK_SIZE, "the game thread's stack");
    low_region_take(); /* the region of Port_LowAlloc, now (see there) */
#endif
#if defined(__x86_64__) && defined(_WIN32)
    low_region_take();
#endif
    map_heap();
#if !defined(PORT_PS3)
    map(0x10000000u, 0x10000, "the hardware registers");
    map(0x12000000u, 0x2000, "the GS registers");
    map(0x70000000u, 0x4000, "the scratchpad");
#endif
    gPortStage = "memory ready, before the program's main";
}

#if defined(PORT_PS3)
/* The PSL1GHT crt walks .ctors only, but this file is compiled by clang, whose constructors go to .init_array.
   The constructor above therefore never runs on the console; main_ps3.c calls this instead, before it enters the
   game. Without it the game's data tables (and gFadeColors) stay zero, because EBOOT.BIN.dat is never applied. */
void Port_Ps3InitMemory(void) {
    static int sDone;

    if (!sDone) {
        sDone = 1;
        Port_MapMemory();
    }
}
#endif

/* The game's malloc (include/port_compat.h renames it): a bump allocator over the heap region, 16-byte aligned. */
void *Port_Malloc(uint32_t size) {
    uint32_t p = (sHeapNext + 15) & ~15u;

    if (size > sHeapEnd - p) {
        fprintf(stderr, "bt3: malloc(0x%X) does not fit in the game heap\n", size);
        exit(2);
    }
    sHeapNext = p + size;
    return Port_Ptr(p);
}

/* Memory the port hands to the game by address (file handles, the "second processor's" memory): zeroed, and below
   4 GB in the 64-bit build, where the game keeps such an address in 4 bytes. The C library's malloc is not safe
   for this there: it moves to mappings far above 4 GB whenever the break area cannot grow. */
#if PORT_LOW_REGION
#if !defined(PORT_PS3)
/* Takes the region of Port_LowAlloc. At the program's start (Port_MapMemory), before anything else can sit at its
   address and before any state is saved: a state restored to before the region existed would otherwise take it a
   second time, somewhere else. */
static void low_region_take(void) {
#ifdef _WIN32
        /* address space only (reserved); pages are committed as the region is used, below */
        sLowArena = VirtualAlloc((void *)(uintptr_t)LOW_ARENA_BASE, LOW_ARENA_SIZE, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_READWRITE);
        if (sLowArena == NULL) {
            sLowArena = low_reserve(LOW_ARENA_SIZE);
        }
        if (sLowArena == NULL) {
            fprintf(stderr, "bt3: no room below 2 GB for the port's own blocks\n");
            exit(2);
        }
        sLowCommitted = sLowArena;
#elif defined(__APPLE__)
        sLowArena = map_at(LOW_ARENA_BASE, LOW_ARENA_SIZE); /* (pages are only taken as they are first used) */
        if (sLowArena == NULL) {
            fprintf(stderr, "bt3: the window has no room for the port's own blocks\n");
            exit(2);
        }
#else
        sLowArena = mmap((void *)(uintptr_t)LOW_ARENA_BASE, LOW_ARENA_SIZE, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
        if (sLowArena == MAP_FAILED || sLowArena != (uint8_t *)(uintptr_t)LOW_ARENA_BASE) { /* taken: anywhere below 4 GB */
            sLowArena = mmap(NULL, LOW_ARENA_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_32BIT, -1, 0);
        }
        if (sLowArena == MAP_FAILED) {
            fprintf(stderr, "bt3: no memory below 4 GB for the port's own blocks\n");
            exit(2);
        }
#endif
        sLowNext = sLowArena;
}

#endif /* !PORT_PS3 */

#endif

void *Port_LowAlloc(size_t size) {
#if PORT_LOW_REGION
    /* From one region at a fixed address, handed out in order, freed blocks reused by size (last freed first).
       The addresses end up in the game's memory (file handles, sound buffers); with the system choosing them they
       differed from run to run, and so did the game's state. This way they depend only on the order of the
       requests. */
    size_t total = (size + 16 + 255) & ~(size_t)255;
    uint64_t *p = NULL;
    int i;

    if (total > 4096) {
        total = (total + 4095) & ~(size_t)4095;
    }
    while (__sync_lock_test_and_set(&sLowLock, 1)) {
    }
    if (sLowArena == NULL) {
        low_region_take();
    }
    for (i = 0; i < sLowSizes; i++) {
        if (sLowList[i].size == total && sLowList[i].head != NULL) {
            p = sLowList[i].head;
            sLowList[i].head = *(void **)p;
            memset(p, 0, total);
            break;
        }
    }
    if (p == NULL) {
        if ((size_t)(sLowArena + LOW_ARENA_SIZE - sLowNext) < total) {
            fprintf(stderr, "bt3: no memory below 4 GB for %zu bytes\n", size);
            exit(2);
        }
        p = (uint64_t *)sLowNext;
        sLowNext += total;
#ifdef _WIN32
        if (sLowNext > sLowCommitted) { /* commit what is new, a megabyte at a time */
            size_t grow = ((size_t)(sLowNext - sLowCommitted) + 0xFFFFF) & ~(size_t)0xFFFFF;
            if ((size_t)(sLowArena + LOW_ARENA_SIZE - sLowCommitted) < grow) {
                grow = (size_t)(sLowArena + LOW_ARENA_SIZE - sLowCommitted);
            }
            if (VirtualAlloc(sLowCommitted, grow, MEM_COMMIT, PAGE_READWRITE) == NULL) {
                fprintf(stderr, "bt3: no memory for the port's own blocks\n");
                exit(2);
            }
            sLowCommitted += grow;
        }
#endif
        /* cleared: after the game's state was restored to an earlier moment, the memory above the restored end
           of the region still holds the blocks of the frames that were undone (a file handle with its read
           position, which made the re-run frame's read loop spin for ever) */
        memset(p, 0, total);
    }
    p[0] = total;
    __sync_lock_release(&sLowLock);
    return p + 2;
#else
    return calloc(1, size);
#endif
}

void Port_LowFree(void *addr) {
#if PORT_LOW_REGION
    if (addr != NULL) {
        uint64_t *p = (uint64_t *)addr - 2, total = p[0];
        int i;
        while (__sync_lock_test_and_set(&sLowLock, 1)) {
        }
        for (i = 0; i < sLowSizes && sLowList[i].size != total; i++) {
        }
        if (i == sLowSizes && sLowSizes < LOW_SIZES) {
            sLowList[sLowSizes].size = total;
            sLowList[sLowSizes].head = NULL;
            sLowSizes++;
        }
        if (i < sLowSizes) { /* (with the table of sizes full the block is simply not reused) */
            *(void **)p = sLowList[i].head;
            sLowList[i].head = p;
        }
        __sync_lock_release(&sLowLock);
    }
#else
    free(addr);
#endif
}
