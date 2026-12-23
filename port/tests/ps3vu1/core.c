/* gs_core.c with a door into its chain walker (test_vu1.c), and nothing of the game or the console around it. */
#define GsGpu_Enabled core_GsGpu_Enabled /* test_vu1.c chooses */
#include "../../src/gs/gs_core.c"

void Test_Chain(uint32_t tadr) { walk_chain(tadr, 1, chain_block); }

uint64_t gDrawVuNs;
unsigned long long gPortSleptNs;
volatile uint32_t gPortDataStripped;
int gPortResim, gsSkipFrame, gPortMenuMode, gGsMainFbp;
int Port_Setting(const char *name, int def) { return def; }
int Port_IsWide(void) { return 0; }
int Port_MenusWide(void) { return 0; }
int Port_AspectMilli(void) { return 1333; }
int Port_PageAspectMilli(void) { return 1333; }
void Port_StageTrace(const char *what) {}
void GsGpu_ListStart(void) {}
void ScrXfade_RequestCapture(void) {}
void ScrXfade_Start(int request, uint32_t seconds) {}
#if defined(PORT_PS3)
void *Port_Ps3MapAddr(uint32_t addr) { return (void *)(uintptr_t)addr; }
uint32_t Port_Ps3EncodeAddr(const volatile void *p) { return (uint32_t)(uintptr_t)p; }
void Port_Ps3VideoPresent(const uint32_t *xrgb, uint32_t width, uint32_t height) {}
int sysGetTimebaseFrequency(void) { return 79800000; }
long long sysGetSystemTime(void) { return 0; }
int gRsx3dPair;
uint64_t gListPart[PARTS], gListPartAt;
uint32_t gListCount[COUNTS];
int gListPartNow;
int Gs_Rsx3dNext(void) { return 0; }
#endif
