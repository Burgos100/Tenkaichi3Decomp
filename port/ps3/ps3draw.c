/*
 * The thread that draws: the game hands it a display list and goes on with its next step, as on the PS2, where the
 * VIF read the list meanwhile (gs_core.c, "The drawing's thread"). The PPU runs two threads at a time. This one is
 * just below the game's (1001), so that the sound's and the loader's take their moments from the drawing.
 */
#include <stdio.h>
#include <stdint.h>
#include <sys/mutex.h>
#include <sys/cond.h> /* (needs what mutex.h includes) */
#include <sys/reent.h>
#include <sys/systime.h>
#include <sys/thread.h>
#include "ps3diag.h"
#include "ps3draw.h"

static sys_mutex_t sLock;
static sys_cond_t sChange;
static volatile int sBusy;
static void (*sList)(void);
static uint64_t sSelf; /* the thread's r13 */
static volatile int sUp;

static uint64_t self(void) {
    uint64_t r13;
    __asm__("mr %0,13" : "=r"(r13));
    return r13;
}

int Port_OnDrawThread(void) { return sSelf != 0 && self() == sSelf; }
int Port_DrawBusy(void) { return __atomic_load_n(&sBusy, __ATOMIC_ACQUIRE); }

/* The C library's state for this thread (ps3memory.c, __getreent): printf makes its numbers in it. The files stay the
   first thread's. NULL on any other thread. */
struct _reent *Port_DrawReent(void) {
    static struct _reent own;
    static int ready;

    if (!Port_OnDrawThread()) {
        return NULL;
    }
    if (!ready) {
        ready = 1;
        _REENT_INIT_PTR(&own);
        own._stdin = _impure_ptr->_stdin;
        own._stdout = _impure_ptr->_stdout;
        own._stderr = _impure_ptr->_stderr;
        own.__sdidinit = 1;
    }
    return &own;
}

static void draw_thread(void *arg) {
    (void)arg;
    sSelf = self();
    __atomic_store_n(&sUp, 1, __ATOMIC_RELEASE);
    for (;;) {
        sysMutexLock(sLock, 0);
        while (!sBusy) {
            sysCondWait(sChange, 0);
        }
        sysMutexUnlock(sLock);
        sList();
        sysMutexLock(sLock, 0);
        __atomic_store_n(&sBusy, 0, __ATOMIC_RELEASE);
        sysCondBroadcast(sChange);
        sysMutexUnlock(sLock);
    }
}

int Port_DrawStart(void (*list)(void)) {
    sys_mutex_attr_t mutex;
    sys_cond_attr_t cond;
    sys_ppu_thread_t tid;
    s32 rc;

    sList = list;
    sysMutexAttrInitialize(mutex);
    sysCondAttrInitialize(cond);
    if ((rc = sysMutexCreate(&sLock, &mutex)) != 0 || (rc = sysCondCreate(&sChange, sLock, &cond)) != 0 ||
        (rc = sysThreadCreate(&tid, draw_thread, NULL, 1002, 0x40000, 0, "bt3_draw")) != 0) {
        fprintf(stderr, "bt3: no drawing thread (%08x): the game's draws\n", (unsigned)rc);
        return 0;
    }
    while (!__atomic_load_n(&sUp, __ATOMIC_ACQUIRE)) {
        sysUsleep(100);
    }
    if (sSelf == 0 || sSelf == self()) { /* the C library's locks (ps3sync.c) would not tell them apart either */
        sSelf = 0;
        Port_DiagStage("los hilos no se distinguen: dibuja el del juego");
        return 0;
    }
    Port_DiagStage("hilo de dibujo en marcha");
    return 1;
}

void Port_DrawPost(void) {
    sysMutexLock(sLock, 0);
    __atomic_store_n(&sBusy, 1, __ATOMIC_RELEASE);
    sysCondBroadcast(sChange);
    sysMutexUnlock(sLock);
}

void Port_DrawWait(void) {
    if (Port_DrawBusy()) {
        sysMutexLock(sLock, 0);
        while (sBusy) {
            sysCondWait(sChange, 0);
        }
        sysMutexUnlock(sLock);
    }
}
