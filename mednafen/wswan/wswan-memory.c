/* Cygne
 *
 * Copyright notice for this file:
 *  Copyright (C) 2002 Dox dox@space.pl
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 */
#include <stdlib.h>
#include <string.h>

#include "wswan.h"
#include "gfx.h"
#include "interrupt.h"
#include "comm.h"
#include "wswan-memory.h"
#include "sound.h"
#include "eeprom.h"
#include "rtc.h"
#include "v30mz.h"
#include "../settings.h"
#include "../state_inline.h"

uint8 wsRAM[65536];
uint8 *wsSRAM = NULL;

const uint8 *wsCartROM;
static uint32 sram_size;
uint32 eeprom_size;

static uint8 ButtonWhich;
static uint8 ButtonReadLatch;  /* Keys of the selected groups at the last vblank */

/* Registers whose bits are only kept */
static uint8 CartControl;      /* Port 0xA0: bits 2 and 3 */
static uint8 NMIControl;       /* Port 0xB7: bit 4 */

static uint32 DMASource;
static uint16 DMADest;
static uint16 DMALength;
static uint8 DMAControl;

static uint32 SoundDMASource, SoundDMASourceSaved;
static uint32 SoundDMALength, SoundDMALengthSaved;
static uint8 SoundDMAControl;
static uint8 SoundDMATimer;

/* 64KB banks of the segments 1 to 3, and the 1MB bank of the others. The high
 * bytes only exist on the Bandai 2003. */
static uint8 BankSelector[4];
static uint8 BankHigh[4];

static bool language;

/* What the Bandai 2003 has beyond the 2001, apart from the clock */
static bool Is2003;
static uint8 SelfFlash;        /* Port 0xCE: bit 0 puts ROM in place of SRAM */
static uint8 GPOControl[2];    /* Ports 0xCC and 0xCD, only kept */

/* WonderWitch: a 512KB MBM29DL400TC flash in place of mask ROM, which is
 * written by way of SelfFlash. Commands take no time. */
static bool IsWW;

enum
{
   FLASH_READ = 0,
   FLASH_UNLOCK1,       /* The first two bytes of a command */
   FLASH_UNLOCK2,
   FLASH_FAST,          /* Programs without unlocking */
   FLASH_FAST_PROGRAM,  /* The next byte is to be programmed */
   FLASH_OLD_FAST_EXIT, /* Only in older states */
   FLASH_PROGRAM
};

static uint8 FlashState;
static bool FlashErase;        /* An erase command follows */
static bool FlashID;           /* Reads return the type of the chip */

/* For WonderWitch, cart SRAM and the flash array live in one
 * contiguous allocation (SRAM first, then the 512KB flash) so the
 * frontend can persist both through the single libretro save-RAM
 * region. Non-NULL only when IsWW. */
static uint8 *WW_SaveBlock;
static uint32 WW_SaveBlockSize;
/* The flash half, which wsCartROM also points to */
static uint8 *WW_Flash;

uint8 *WSwan_GetWWSaveBlock(uint32 *size)
{
   if(size)
      *size = WW_SaveBlockSize;
   return WW_SaveBlock;
}

extern MDFN_HIDDEN uint16 WSButtonStatus;

static void UpdateReadMap(void);

/* In the ROM image. Segment 1 is only ROM with SelfFlash. */
static INLINE uint32 ROMAddress(uint32 A)
{
   unsigned segment = (A >> 16) & 0xF;
   uint32 bank      = (segment < 4)
      ? (BankSelector[segment] | ((uint32)BankHigh[segment] << 8))
      : (((uint32)BankSelector[0] << 4) | segment);

   return ((bank & ((rom_size >> 16) - 1)) << 16) | (A & 0xFFFF);
}

static void EraseFlashSector(uint32 A)
{
   /* The last 128KB are divided up */
   static const uint32 start[] = { 0x60000, 0x64000, 0x6C000, 0x6E000, 0x70000, 0x72000, 0x74000, 0x7C000, 0x80000 };
   unsigned i;

   if(A < start[0])
   {
      memset(WW_Flash + (A & ~(uint32)0xFFFF), 0xFF, 0x10000);
      return;
   }

   for(i = 0; A >= start[i + 1]; i++);
   memset(WW_Flash + start[i], 0xFF, start[i + 1] - start[i]);
}

static void WriteFlash(uint32 A, uint8 V)
{
   switch(FlashState)
   {
      default:
         if(V == 0xF0)
            FlashID = false;
         else if(V == 0xAA && (A & 0xFFF) == 0xAAA)
            FlashState = FLASH_UNLOCK1;
         break;

      case FLASH_UNLOCK1:
         if(V == 0x55 && (A & 0xFFF) == 0x555)
            FlashState = FLASH_UNLOCK2;
         else
         {
            FlashState = FLASH_READ;
            FlashErase = false;
         }
         break;

      case FLASH_UNLOCK2:
         FlashState = FLASH_READ;
         if(FlashErase)
         {
            FlashErase = false;
            if(V == 0x10)
               memset(WW_Flash, 0xFF, 524288);
            else if(V == 0x30)
               EraseFlashSector(A);
            break;
         }
         switch(V)
         {
            case 0x20: FlashState = FLASH_FAST; break;
            case 0x80: FlashErase = true; break;
            case 0x90: FlashID = true; break;
            case 0xA0: FlashState = FLASH_PROGRAM; break;
            case 0xF0: FlashID = false; break;
         }
         break;

      case FLASH_FAST:
         if(V == 0xA0)
            FlashState = FLASH_FAST_PROGRAM;
         else if(V == 0x90)
            FlashState = FLASH_READ;
         break;

      case FLASH_FAST_PROGRAM:
      case FLASH_PROGRAM:
         /* Only erasing sets bits */
         WW_Flash[A] &= V;
         FlashState   = (FlashState == FLASH_PROGRAM) ? FLASH_READ : FLASH_FAST;
         break;
   }

   UpdateReadMap();
}

void WSwan_writemem20(uint32 A, uint8 V)
{
   uint32 offset = A & 0xffff;
   uint32   bank = (A>>16) & 0xF;

   if(!bank) /*RAM*/
   {
      if((offset >> 6) == SampleRAMPos)
         WSwan_SoundUpdate();

      wsRAM[offset] = V;

      if(offset >= 0x2000 && offset < 0xC000)
         WSWan_TCacheInvalidByAddr(offset);
      else if(offset >= 0xFE00)
         WSwan_GfxWSCPaletteRAMWrite(offset);
   }
   else if(bank == 1)
   {
      if(SelfFlash & 0x01)
      {
         if(IsWW)
            WriteFlash(ROMAddress(A), V);
      }
      else if(sram_size)
         wsSRAM[(offset | (BankSelector[1] << 16)) & (sram_size - 1)] = V;
   }
}

/* Lends the CPU the banks that read as plain memory. SRAM is only one of
 * them if it fills the bank. */
static void UpdateReadMap(void)
{
   uint32 i;

   v30mz_read_map[0] = wsRAM;
   if(SelfFlash & 0x01)
      v30mz_read_map[1] = (FlashID || FlashState == FLASH_FAST || FlashState == FLASH_FAST_PROGRAM)
         ? NULL : &wsCartROM[ROMAddress(0x10000)];
   else
      v30mz_read_map[1] = (sram_size >= 65536)
         ? &wsSRAM[((uint32)BankSelector[1] << 16) & (sram_size - 1)] : NULL;

   for(i = 2; i < 16; i++)
      v30mz_read_map[i] = FlashID ? NULL : &wsCartROM[ROMAddress(i << 16)];
}

/* Lends the CPU the RAM that WSwan_writemem20() only stores to: all but the sound
 * samples, the tiles and the palettes */
void WSwan_UpdateWriteMap(void)
{
   v30mz_ram = wsRAM;
   memset(v30mz_ram_plain, true, sizeof(v30mz_ram_plain));
   memset(&v30mz_ram_plain[0x2000 >> 6], false, 0xA000 >> 6);
   memset(&v30mz_ram_plain[0xFE00 >> 6], false, 0x0200 >> 6);
   v30mz_ram_plain[SampleRAMPos] = false;
}

uint8 WSwan_readmem20(uint32 A)
{
   uint32 bank = (A >> 16) & 0xF;

   if(!bank)
      return wsRAM[A & 0xFFFF];

   if(bank == 1 && !(SelfFlash & 0x01))
      return sram_size
         ? wsSRAM[((A & 0xFFFF) | (BankSelector[1] << 16)) & (sram_size - 1)] : 0;

   A = ROMAddress(A);

   if(FlashID)
   {
      /* Of the manufacturer and the chip, in the first two words */
      static const uint8 id[4] = { 0x04, 0x00, 0x0C, 0x22 };
      /* The bus of segment 1 has eight bits */
      if((A & 0x1FFF) >= 4 || (bank == 1 && (A & 1)))
         return 0;
      return id[A & 3];
   }

   /* The status of the last byte that was programmed: it is finished */
   if(bank == 1 && (FlashState == FLASH_FAST || FlashState == FLASH_FAST_PROGRAM))
      return (wsCartROM[A] & 0x80) | 0x04;

   return wsCartROM[A];
}

/* Cycles left. The clock wraps around, so an end that is far off has passed. */
uint32 WSwan_SerialLeft(uint32 end)
{
   uint32 left = end - v30mz_clock;
   return (left <= 64 * SERIAL_BIT) ? left : 0;
}

/* The keys of the groups that are selected */
static uint8 ReadKeys(void)
{
   uint8 ret = 0;

   if(ButtonWhich & 0x4) /*buttons*/
      ret |= ((WSButtonStatus >> 8) << 1) & 0xF;

   if(ButtonWhich & 0x2) /* H/X cursors */
      ret |= WSButtonStatus & 0xF;

   if(ButtonWhich & 0x1) /* V/Y cursors */
      ret |= (WSButtonStatus >> 4) & 0xF;

   return ret;
}

void WSwan_PollKeys(void)
{
   uint8 keys = ReadKeys();

   if(keys & ~ButtonReadLatch)
      WSwan_Interrupt(WSINT_KEY_PRESS);
   ButtonReadLatch = keys;
}

/* Only from RAM, and from ROM that is 16 bits wide and without a wait state */
static INLINE bool DMACanRead(uint32 A)
{
   return A < 0x10000 || (A >= 0x20000 && (CartControl & 0x0C) == 0x04);
}

static void ws_CheckDMA(void)
{
   if((DMAControl & 0x80) && DMALength && DMACanRead(DMASource))
   {
      /* The CPU waits */
      v30mz_stall(5 + DMALength);

      while(DMALength)
      {
         if(DMACanRead(DMASource))
         {
            WSwan_writemem20(DMADest, WSwan_readmem20(DMASource));
            WSwan_writemem20(DMADest+1, WSwan_readmem20(DMASource+1));
         }

         if(DMAControl & 0x40)
         {
            DMASource -= 2;
            DMADest -= 2;
         }
         else
         {
            DMASource += 2;
            DMADest += 2;
         }
         DMASource &= 0x000FFFFE;
         DMALength -= 2;
      }
   }
   DMAControl &= ~0x80;
}

static void CheckSoundDMA(void)
{
   if(!(SoundDMAControl & 0x80))
      return;

   if(!SoundDMATimer)
   {
      /* On hold, it writes zeroes and stays where it is */
      bool hold    = (SoundDMAControl & 0x04) != 0;
      uint8 zebyte = hold ? 0 : WSwan_readmem20(SoundDMASource);

      if(SoundDMAControl & 0x10)
         WSwan_HyperVoiceDMA(zebyte);
      else
         WSwan_SoundWrite(0x89, zebyte);

      if(!hold)
      {
         if(SoundDMAControl & 0x40)
            SoundDMASource--;
         else
            SoundDMASource++;
         SoundDMASource &= 0x000FFFFF;

         SoundDMALength--;
         SoundDMALength &= 0x000FFFFF;
      }
      if(!hold && !SoundDMALength)
      {
         if(SoundDMAControl & 8)
         {
            SoundDMALength = SoundDMALengthSaved;
            SoundDMASource = SoundDMASourceSaved;
         }
         else
         {
            SoundDMAControl &= ~0x80;
         }
      }

      switch(SoundDMAControl & 3)
      {
         case 0: SoundDMATimer = 5; break;
         case 1: SoundDMATimer = 3; break;
         case 2: SoundDMATimer = 1; break;
         case 3: SoundDMATimer = 0; break;
      }
   }
   else
   {
      SoundDMATimer--;
   }
}

void WSwan_CheckSoundDMA(void)
{
   CheckSoundDMA();
   WSwan_HyperVoiceTick();
}

uint8 WSwan_readport(uint32 number)
{
   number &= 0xFF;

   /* The DMA registers only exist in color mode */
   if(number >= 0x40 && number <= 0x5F && !WSwan_GfxColorMode())
      return(0);

   if((number >= 0x80 && number <= 0x9F) || (number >= 0x64 && number <= 0x6B))
      return(WSwan_SoundRead(number));
   else if(number <= 0x3F || (number >= 0xA1 && number <= 0xAF) || (number == 0x60))
      return(WSwan_GfxRead(number));
   else if((number >= 0xBA && number <= 0xBE) || (number >= 0xC4 && number <= 0xC8))
      return(WSwan_EEPROMRead(number));
   else if(number >= 0xCA && number <= 0xCB)
      return(WSwan_RTCRead(number));
   else switch(number)
   {
      case 0x40: return(DMASource >> 0);
      case 0x41: return(DMASource >> 8);
      case 0x42: return(DMASource >> 16);

      case 0x44: return(DMADest >> 0);
      case 0x45: return(DMADest >> 8);

      case 0x46: return(DMALength >> 0);
      case 0x47: return(DMALength >> 8);

      case 0x48: return(DMAControl);

      case 0xA0: return((wsc ? 0x83 : 0x81) | CartControl);

      case 0xB0:
      case 0xB2:
      case 0xB4:
      case 0xB6: return(WSwan_InterruptRead(number));

      case 0xC0: return(BankSelector[0]);
      case 0xC1: return(BankSelector[1]);
      case 0xC2: return(BankSelector[2]);
      case 0xC3: return(BankSelector[3]);

      case 0x4a: return(SoundDMASource >> 0);
      case 0x4b: return(SoundDMASource >> 8);
      case 0x4c: return(SoundDMASource >> 16);
      case 0x4e: return(SoundDMALength >> 0);
      case 0x4f: return(SoundDMALength >> 8);
      case 0x50: return(SoundDMALength >> 16);
      case 0x52: return(SoundDMAControl);

      case 0xB1:
      case 0xb3: return(Comm_Read(number));
      case 0xb5: return((ButtonWhich << 4) | ReadKeys());
      case 0xB7: return(NMIControl);
   }

   if(Is2003) switch(number)
   {
      case 0xCC:
      case 0xCD: return(GPOControl[number - 0xCC]);
      case 0xCE: return(SelfFlash);
      case 0xCF: return(BankSelector[0]);
      case 0xD0:
      case 0xD2:
      case 0xD4: return(BankSelector[1 + ((number - 0xD0) >> 1)]);
      case 0xD1:
      case 0xD3:
      case 0xD5: return(BankHigh[1 + ((number - 0xD0) >> 1)]);
   }

   if(number >= 0xC8)
      return(0xD0 | language);

   return(0);
}

void WSwan_writeport(uint32 IOPort, uint8 V)
{
   IOPort &= 0xFF;

   if(IOPort >= 0x40 && IOPort <= 0x5F && !WSwan_GfxColorMode())
      return;

   if((IOPort >= 0x80 && IOPort <= 0x9F) || (IOPort >= 0x64 && IOPort <= 0x6B))
      WSwan_SoundWrite(IOPort, V);
   else if((IOPort >= 0x00 && IOPort <= 0x3F) || (IOPort >= 0xA1 && IOPort <= 0xAF) || (IOPort == 0x60))
      WSwan_GfxWrite(IOPort, V);
   else if((IOPort >= 0xBA && IOPort <= 0xBE) || (IOPort >= 0xC4 && IOPort <= 0xC8))
      WSwan_EEPROMWrite(IOPort, V);
   else if(IOPort >= 0xCA && IOPort <= 0xCB)
      WSwan_RTCWrite(IOPort, V);
   else switch(IOPort)
   {
      case 0x40: DMASource &= 0xFFFF00; DMASource |= (V << 0) & ~1; break;
      case 0x41: DMASource &= 0xFF00FF; DMASource |= (V << 8); break;
      case 0x42: DMASource &= 0x00FFFF; DMASource |= ((V & 0x0F) << 16); break;

      case 0x44: DMADest &= 0xFF00; DMADest |= (V << 0) & ~1; break;
      case 0x45: DMADest &= 0x00FF; DMADest |= (V << 8); break;

      case 0x46: DMALength &= 0xFF00; DMALength |= (V << 0) & ~1; break;
      case 0x47: DMALength &= 0x00FF; DMALength |= (V << 8); break;

      case 0x48: DMAControl = V & ~0x3F;
                 ws_CheckDMA(); 
                 break;

      case 0x4a: SoundDMASource &= 0xFFFF00; SoundDMASource |= (V << 0); SoundDMASourceSaved = SoundDMASource; break;
      case 0x4b: SoundDMASource &= 0xFF00FF; SoundDMASource |= (V << 8); SoundDMASourceSaved = SoundDMASource; break;
      case 0x4c: SoundDMASource &= 0x00FFFF; SoundDMASource |= ((V & 0xF) << 16); SoundDMASourceSaved = SoundDMASource; break;
      /* 0x4d: unused? */
      case 0x4e: SoundDMALength &= 0xFFFF00; SoundDMALength |= (V << 0); SoundDMALengthSaved = SoundDMALength; break;
      case 0x4f: SoundDMALength &= 0xFF00FF; SoundDMALength |= (V << 8); SoundDMALengthSaved = SoundDMALength; break;
      case 0x50: SoundDMALength &= 0x00FFFF; SoundDMALength |= ((V & 0xF) << 16); SoundDMALengthSaved = SoundDMALength; break;
      /* 0x51: unused? */
      case 0x52: SoundDMAControl = V & (SoundDMALength ? 0xDF : 0x5F);
                 break;

      case 0xA0: CartControl = V & 0x0C; break;

      case 0xB0:
      case 0xB2:
      case 0xB6: WSwan_InterruptWrite(IOPort, V); break;

      case 0xB1:
      case 0xB3: Comm_Write(IOPort, V); break;

      case 0xb5: ButtonWhich = (V >> 4) & 0x7; break;
      case 0xB7: NMIControl = V & 0x10; break;

      case 0xC0: BankSelector[0] = V & 0x3F; UpdateReadMap(); break;
      case 0xC1: BankSelector[1] = V; UpdateReadMap(); break;
      case 0xC2: BankSelector[2] = V; UpdateReadMap(); break;
      case 0xC3: BankSelector[3] = V; UpdateReadMap(); break;
   }

   if(Is2003 && IOPort >= 0xCC && IOPort <= 0xD5)
   {
      if(IOPort <= 0xCD)
         GPOControl[IOPort - 0xCC] = V & 0x0F;
      else if(IOPort == 0xCE)
         SelfFlash = V & 0x01;
      else if(IOPort == 0xCF)
         BankSelector[0] = V & 0x3F;
      else if(IOPort & 1)
         BankHigh[1 + ((IOPort - 0xD0) >> 1)] = V & 0x03;
      else
         BankSelector[1 + ((IOPort - 0xD0) >> 1)] = V;
      UpdateReadMap();
   }
}

void WSwan_MemoryKill(void)
{
   /* On WonderWitch, SRAM and the ROM are both part of the save block */
   if(WW_SaveBlock)
      free(WW_SaveBlock);
   else if(wsSRAM)
      free(wsSRAM);

   WW_SaveBlock     = NULL;
   WW_SaveBlockSize = 0;
   WW_Flash         = NULL;
   wsSRAM           = NULL;
   wsCartROM        = NULL;
}

bool WSwan_MemoryInit(uint32 ssize, bool Is2003_arg, bool IsWW_arg)
{
   language  = setting_wswan_language != 0;
   Is2003    = Is2003_arg;
   IsWW      = IsWW_arg;
   sram_size = ssize;

   /* WSwan_EEPROMInit() will also clear wsEEPROM */
   WSwan_EEPROMInit(setting_wswan_name, setting_wswan_byear, setting_wswan_bmonth,
         setting_wswan_bday, setting_wswan_sex, setting_wswan_blood);

   if(IsWW)
   {
      /* One block: [SRAM | flash]. The flash half replaces the image
       * wsCartROM points to, so writes made through the flash state
       * machine land directly in the frontend-persisted region. */
      WW_SaveBlockSize = sram_size + 524288;
      WW_SaveBlock     = (uint8*)malloc(WW_SaveBlockSize);

      if(!WW_SaveBlock)
         return false;

      WW_Flash         = WW_SaveBlock + sram_size;

      memset(WW_SaveBlock, 0, sram_size);
      memcpy(WW_Flash, wsCartROM, 524288);

      wsCartROM = WW_Flash;
      wsSRAM    = sram_size ? WW_SaveBlock : NULL;
   }
   else if(sram_size)
   {
      wsSRAM = (uint8*)calloc(1, sram_size);

      if(!wsSRAM)
         return false;
   }

   return true;
}

void WSwan_MemoryReset(void)
{
   memset(wsRAM, 0, 65536);

   wsRAM[0x75AC] = 0x41;
   wsRAM[0x75AD] = 0x5F;
   wsRAM[0x75AE] = 0x43;
   wsRAM[0x75AF] = 0x31;
   wsRAM[0x75B0] = 0x6E;
   wsRAM[0x75B1] = 0x5F;
   wsRAM[0x75B2] = 0x63;
   wsRAM[0x75B3] = 0x31;

   memset(BankSelector, 0, sizeof(BankSelector));
   memset(BankHigh, 0x03, sizeof(BankHigh));
   memset(GPOControl, 0, sizeof(GPOControl));
   SelfFlash  = 0;
   FlashState = FLASH_READ;
   FlashErase = false;
   FlashID    = false;
   UpdateReadMap();

   ButtonWhich = 0;
   ButtonReadLatch = 0;
   CartControl = 0x04;
   NMIControl = 0;
   DMASource = 0;
   DMADest = 0;
   DMALength = 0;
   DMAControl = 0;

   SoundDMASource = SoundDMASourceSaved = 0;
   SoundDMALength = SoundDMALengthSaved = 0;
   SoundDMAControl = 0;
   SoundDMATimer = 0;

}

int WSwan_MemoryStateAction(StateMem *sm, int load, int data_only)
{
   SFORMAT StateRegs[] =
   {
      SFARRAYN(wsRAM, 65536, "RAM"),
      SFARRAYN(sram_size ? wsSRAM : NULL, sram_size, "SRAM"),
      SFVAR(ButtonWhich),
      SFVAR(ButtonReadLatch),
      SFVAR(CartControl),
      SFVAR(NMIControl),
      SFVAR(WSButtonStatus),
      SFVAR(DMASource),
      SFVAR(DMADest),
      SFVAR(DMALength),
      SFVAR(DMAControl),

      SFVAR(SoundDMASource),
      SFVAR(SoundDMASourceSaved),
      SFVAR(SoundDMALength),
      SFVAR(SoundDMALengthSaved),
      SFVAR(SoundDMAControl),
      SFVAR(SoundDMATimer),

      SFARRAY(BankSelector, 4),

      SFARRAY(BankHigh, 4),
      SFARRAY(GPOControl, 2),
      SFVARN(SelfFlash, "WW_FlashLock"),
      SFVARN(FlashState, "WW_FWSM"),
      SFVARN_BOOL(FlashErase, "FlashErase"),
      SFVARN_BOOL(FlashID, "FlashID"),
      /* WonderWitch flash is mutable cart storage; serializing it
       * keeps savestates (and runahead/netplay resimulation)
       * self-contained. NULL/0 for normal carts. */
      SFARRAYN(IsWW ? WW_Flash : NULL, IsWW ? 524288 : 0, "WWFLASH"),

      SFEND
   };

   if(!MDFNSS_StateAction(sm, load, data_only, StateRegs, "MEMR", false))
      return(0);

   if(load)
   {
      uint32 A;

      /* Sanitize DMA state loaded from the savestate. In particular
       * DMALength must stay even: ws_CheckDMA() decrements it by 2
       * in a while(DMALength) loop, so an odd value smuggled in via
       * a corrupt savestate would never reach zero and hang the
       * core. The port write handlers already enforce these masks;
       * apply the same invariants here. (Upstream 0.9.39.2.) */
      ButtonWhich &= 0x7;
      CartControl &= 0x0C;
      NMIControl  &= 0x10;

      /* Without the registers these need to be off */
      SelfFlash  &= Is2003 ? 0x01 : 0x00;
      FlashID     = FlashID && IsWW;
      FlashErase  = FlashErase && IsWW;
      if(!IsWW || FlashState > FLASH_PROGRAM || FlashState == FLASH_OLD_FAST_EXIT)
         FlashState = FLASH_READ;
      UpdateReadMap();

      DMADest              &= 0xFFFE;
      DMALength            &= 0xFFFE;
      DMASource            &= 0x000FFFFE;
      SoundDMASource       &= 0x000FFFFF;
      SoundDMASourceSaved  &= 0x000FFFFF;
      SoundDMALength       &= 0x000FFFFF;
      SoundDMALengthSaved  &= 0x000FFFFF;

      for(A = 0xfe00; A <= 0xFFFF; A++)
         WSwan_GfxWSCPaletteRAMWrite(A);
   }
   return(1);
}
