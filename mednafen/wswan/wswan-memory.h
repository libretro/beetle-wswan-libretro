#ifndef __WSWAN_MEMORY_H
#define __WSWAN_MEMORY_H

#include "../state.h"

#ifdef __cplusplus
extern "C" {
#endif

extern MDFN_HIDDEN uint8 wsRAM[65536];
extern MDFN_HIDDEN uint8 wsEEPROM[2048];
/* rom_size bytes, either borrowed or owned by the loader. On WonderWitch
 * WSwan_MemoryInit() replaces the image with a writable copy. */
extern MDFN_HIDDEN const uint8 *wsCartROM;
extern MDFN_HIDDEN uint32 eeprom_size;
extern MDFN_HIDDEN uint8 *wsSRAM;

/* Set wsCartROM and rom_size first. Returns false if out of memory. */
bool WSwan_MemoryInit(uint32 ssize, bool IsWW);
void WSwan_MemoryKill(void);

uint8 WSwan_readmem20(uint32);
void WSwan_writemem20(uint32 address,uint8 data);

void WSwan_writeport(uint32 IOPort, uint8 V);
uint8 WSwan_readport(uint32 number);

/* WonderWitch variants: identical to the above plus the flash
 * window in bank 1 and the flash lock register at port 0xCE. */
uint8 WSwan_readmem20_WW(uint32);
void WSwan_writemem20_WW(uint32 address,uint8 data);
void WSwan_writeport_WW(uint32 IOPort, uint8 V);
uint8 WSwan_readport_WW(uint32 number);

/* WonderWitch only: contiguous [SRAM | flash] block exposed to
 * the frontend as libretro save RAM. NULL for normal carts. */
uint8 *WSwan_GetWWSaveBlock(uint32 *size);

void WSwan_MemoryReset(void);
int WSwan_MemoryStateAction(StateMem *sm, int load, int data_only);

void WSwan_CheckSoundDMA(void);

/* Chips on the serial bus of the cartridge take 8 cycles for each bit. A
 * transfer is under way until v30mz_clock reaches end. */
#define SERIAL_BIT 8
uint32 WSwan_SerialLeft(uint32 end);

/* Once a frame, raises the interrupt for keys that were pressed */
void WSwan_PollKeys(void);

/* Call when SampleRAMPos has changed */
void WSwan_UpdateWriteMap(void);

#ifdef __cplusplus
}
#endif

#endif
