/* The console test's log (ps3diag.c). All of these do nothing without test_console_log=1. */
#ifndef PS3DIAG_H
#define PS3DIAG_H
#include <stdint.h>
void Port_DiagStart(const char *program);
void Port_DiagGame(void);
int Port_DiagStage(const char *what);
void Port_DiagBlank(void);
void Port_DiagFrame(unsigned long long listNs, unsigned long long heldNs, unsigned long long sleptNs, unsigned long long restNs);
void Port_DiagPanel(const char *setting, int on); /* a setting was changed in the panel (ps3panel.c) */
void Port_DiagSize(unsigned from, unsigned to, unsigned us, const uint32_t times[2]); /* the scene's lines changed by themselves */
void Port_DiagPhoto(int number); /* one was written; 0: it could not be */
void Port_DiagRead(uint64_t bytes, uint64_t since, int game);
void Port_DiagWait(uint64_t since);
#endif
