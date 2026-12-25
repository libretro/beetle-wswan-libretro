#ifndef __WSWAN_RTC_H
#define __WSWAN_RTC_H

#include "../mednafen-types.h"
#include "../state.h"

#ifdef __cplusplus
extern "C" {
#endif

void WSwan_RTCWrite(uint32 A, uint8 V);
uint8 WSwan_RTCRead(uint32 A);
void WSwan_RTCInit(void);

/* Always up to date. Call WSwan_RTCLoadSave() after writing to it. */
#define RTC_SAVE_SIZE 18
uint8 *WSwan_RTCSaveData(void);
void WSwan_RTCLoadSave(void);

void WSwan_RTCReset(void);
void WSwan_RTCClock(uint32 cycles);
int WSwan_RTCStateAction(StateMem *sm, int load, int data_only);

#ifdef __cplusplus
}
#endif

#endif
