#ifndef __WSWAN_SOUND_H
#define __WSWAN_SOUND_H

#include "../state.h"

#ifdef __cplusplus
extern "C" {
#endif

void WSwan_SoundInit(void);

void WSwan_SoundReset(void);

bool WSwan_SetSoundRate(uint32 rate);

/* Writes up to MaxFrames interleaved stereo frames to SoundBuf */
int32 WSwan_SoundFlush(int16 *SoundBuf, int32 MaxFrames);

int WSwan_SoundStateAction(StateMem *sm, int load, int data_only);

void WSwan_SoundWrite(uint32, uint8);
uint8 WSwan_SoundRead(uint32);
/* Takes a sample from sound DMA */
void WSwan_HyperVoiceDMA(uint8 V);
/* To be called at 24000 Hz, after sound DMA */
void WSwan_HyperVoiceTick(void);
/* Wave table address in units of 64 bytes. WSwan_SoundUpdate() must be
 * called before the table is written to. */
extern MDFN_HIDDEN uint8 SampleRAMPos;
void WSwan_SoundUpdate(void);

#ifdef __cplusplus
}
#endif

#endif
