/*
 * The clock on PS3: newlib's headers declare neither clock_gettime nor nanosleep, and none of the
 * libraries provide them (checked: libc.a, libsysbase.a, librt.a, liblv2.a), so the port provides its
 * own on LV2's system clock, sysGetSystemTime()
 * (<lv2/systime.h>, microseconds since the machine booted).
 *
 * nanosleep gives the processor away (LV2's sys_timer_usleep) until SPIN_US before the moment, for the
 * loader and the sound, and spins the rest: LV2 only promises to sleep at least as long as asked.
 */
#include <time.h>
#include <stdint.h>
#include <lv2/systime.h>
#include <ppu-lv2.h>

#define US (1000000ull)
#define SPIN_US 1000 /* calibrate on a console: the test's log has the longest gPortOversleepUs */
unsigned gPortOversleepUs; /* how much longer than asked LV2 slept, at worst (ps3diag.c) */

void clock_gettime(int id, struct timespec *ts) {
    (void)id; /* only CLOCK_MONOTONIC is used (plat_stub.c) */
    unsigned long long us = (unsigned long long)sysGetSystemTime();
    ts->tv_sec = (time_t)(us / US);
    ts->tv_nsec = (long)((us % US) * 1000ull);
}

void nanosleep(const struct timespec *req, struct timespec *rem) {
    (void)rem;
    unsigned long long us = (unsigned long long)req->tv_sec * US + (unsigned long long)req->tv_nsec / 1000ull;
    uint64_t until = sysGetSystemTime() + us;

    if (us > SPIN_US) {
        uint64_t now;
        lv2syscall1(141, us - SPIN_US); /* sys_timer_usleep */
        now = sysGetSystemTime();
        if (now > until - SPIN_US && now - (until - SPIN_US) > gPortOversleepUs) {
            gPortOversleepUs = (unsigned)(now - (until - SPIN_US));
        }
    }
    while ((unsigned long long)sysGetSystemTime() < until) {
    }
}

/* The time base's ticks per second (gs_core.c). PSL1GHT has it only as an inline in <sys/systime.h>. */
uint64_t sysGetTimebaseFrequency(void) {
    lv2syscall0(147);
    return_to_user_prog(uint64_t);
}
