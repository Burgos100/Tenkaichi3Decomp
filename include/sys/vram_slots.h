#ifndef SYS_VRAM_SLOTS_H
#define SYS_VRAM_SLOTS_H

#include "types.h"

/* Persistent GS blocks for the menus' static textures (PS3 port). The menus upload the same textures to the
   same scratch block every frame; the renderer can only skip an upload whose destination still holds the same
   bytes, and the scratch is overwritten by the next texture. A texture given a slot of its own is uploaded
   there once, and the renderer's upload cache then hits (skips the copy) while its bytes do not change.
   `kind` keeps the Flash and sprite keys apart; `owner` is the texture file and `index` the entry in it.
   `blocks` is the texture's footprint in 256-byte GS blocks. The slot is page-aligned so that two slots never
   share an 8 KB page (the upload cache tracks generations per page).
   Returns the slot's block address, or -1 when there is no room: the caller then uses the old scratch block. */
s32 VramSlot_Pixels(s32 kind, u32 owner, s32 index, s32 blocks);

/* The same for a texture's palette: a small pool shared by all textures, packed five blocks apart. Palettes
   may share pages with each other (they are tiny), but not with any pixel slot. Returns the block address, or
   -1 (the caller then puts the palette behind the pixels, as before). */
s32 VramSlot_Palette(s32 kind, u32 owner, s32 index);

#endif
