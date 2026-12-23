/* The picture between two steps: gs_interp3d.c. */
#ifndef GS_INTERP3D_H
#define GS_INTERP3D_H
#include <stdint.h>

/* What a draw is of. Below INTERP_STAGE: vertex program 0's layers (gs_vu1.c), with bones; the stage; a fighter's shadow
   on the ground. */
enum { INTERP_STAGE = 6, INTERP_SHADOW };
enum { INTERP_DRAWS = 8192, INTERP_GROUPS = 3 }; /* draws in a picture; groups of eight constants, 0..23 */
typedef struct InterpMemory InterpMemory;

uint32_t Interp_MemorySize(void);
void Interp_Init(InterpMemory *memory);
void Interp_Begin(int keep);
void Interp_Load(int group, uint32_t quads, const void *values);
void Interp_Draw(int kind, uint32_t name, uint32_t view, const float *rep);
uint32_t Interp_Name(const float *vertices, uint32_t count);
int Interp_Blend(const void *from, void *to, const float offset[2]);
#endif
