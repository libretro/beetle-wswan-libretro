#ifndef __WSWAN_GFX_H
#define __WSWAN_GFX_H

#include "../state.h"
#include "../video.h"

#ifdef __cplusplus
extern "C" {
#endif

void wsMakeTiles(void);
void WSWan_TCacheInvalidByAddr(uint32);

/* Returns true on the line after which a frame is complete */
bool wsExecuteLine(MDFN_Surface *surface, bool skip);
/* True if the next line is the first of a frame, which is then complete
 * within 145 lines */
bool wsAtFrameStart(void);
/* Draws the frame in progress again from its first line */
void wsRedrawFrame(void);

void WSwan_SetMonoPalette(int depth, uint32 mono_start, uint32 mono_end);

void WSwan_SetPixelFormat(int depth, uint32 mono_start, uint32 mono_end);

void WSwan_GfxReset(void);

uint8 WSwan_GfxRead(uint32 A);

/* Color mode, which some registers only exist in */
bool WSwan_GfxColorMode(void);

int WSwan_GfxStateAction(StateMem *sm, int load, int data_only);

void WSwan_GfxWrite(uint32 A, uint8 V);
void WSwan_GfxWSCPaletteRAMWrite(uint32 ws_offset);

#ifdef __cplusplus
}
#endif


#endif
