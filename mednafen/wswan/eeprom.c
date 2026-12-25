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
#include <ctype.h>
#include <string.h>

#include "wswan.h"
#include "eeprom.h"
#include "wswan-memory.h"
#include "v30mz.h"
#include "../state_inline.h"

uint8_t wsEEPROM[2048];
static uint8_t iEEPROM[0x800];
static const uint8_t iEEPROM_Init[0x400] = 
{
   255,255,255,255,255,255,192,255,0,0,0,0,
   0,0,0,0,0,0,0,0,0,0,0,0,
   0,0,127,0,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,0,0,0,0,0,0,
   0,0,0,0,0,0,0,0,0,0,0,0,
   0,0,0,0,0,0,0,0,0,0,0,0,
   0,0,0,0,0,0,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255, 
   0,252,255,1,255,253,255,253,255,253,255,253,
   255,253,255,253,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   0,0,3,3,0,0,0,64,128,0,0,0,
   0,0,0,0,0,0,0,0,0,0,0,0,
   0,0,0,0,0,0,0,0,0,0,0,0,
   0,0,0,0,0,0,0,0,0,0,0,0,
   135,5,140,9,5,12,139,12,144,0,0,2,
   0,76,165,0,128,0,0,0,255,127,255,127,
   255,127,255,127,255,127,255,127,255,127,255,127,
   255,127,255,127,255,127,255,127,255,127,255,127,
   255,127,255,127,255,127,255,127,255,127,255,127,
   255,127,255,127,255,127,255,127,255,127,255,127,
   255,127,255,127,255,127,255,127,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   0,0,6,6,6,6,6,0,0,0,0,0,
   1,128,15,0,1,1,1,15,0,0,0,0,
   0,0,0,0,0,0,0,0,0,0,0,0,
   0,0,0,0,0,0,0,0,0,0,0,0,
   0,0,0,0,0,0,0,0,0,0,0,0,
   0,0,0,0,0,0,0,0,0,0,0,0,
   0,0,0,0,0,0,0,0,0,0,0,0,
   0,0,0,0,0,0,0,0,0,0,0,0,
   'C'-54,'Y'-54,'G'-54,'N'-54,'E'-54,0,0,0,0,0,0,0,0,0,0,
   0,32,1,1,33,1,4,0,1,
   0,152,60,127,74,1,53,1,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255,255,255,255,255,255,255,255,255,
   255,255,255,255
};

/* A 93C46 (64 words) or 93C76/93C86 (512/1024 words) serial EEPROM, with the
 * controller that feeds it from three registers. The console has one, and
 * some cartridges have one for the save. */
typedef struct
{
   uint16_t command;   /* Start bit, two bits of opcode, and address */
   uint16_t input;     /* To write */
   uint16_t output;    /* Read last */
   uint8_t done;       /* A word was read */
   uint8_t unlocked;   /* Accepts writes */
   uint8_t protect;    /* The console's owner data is not to be written */
   uint32_t end;       /* When the command has been sent, and any data */
} eeprom_t;

static eeprom_t iEEP, EEP;

/* What bits 4-7 of the control port start; anything else does nothing */
enum
{
   CONTROL_READ    = 0x10,
   CONTROL_WRITE   = 0x20,
   CONTROL_SHORT   = 0x40, /* Commands without data */
   CONTROL_PROTECT = 0x80  /* Only of the console's own */
};

#define PROTECTED_FROM 0x30 /* In words */

static uint16_t LoadWord(const uint8_t *mem, uint32_t word)
{
   return mem[word * 2] | (mem[word * 2 + 1] << 8);
}

/* words is a power of two */
static void StoreWord(const eeprom_t *eep, uint8_t *mem, uint32_t words, uint32_t word, uint16_t V)
{
   word &= words - 1;
   if(eep->protect && word >= PROTECTED_FROM)
      return;
   mem[word * 2]     = V & 0xFF;
   mem[word * 2 + 1] = V >> 8;
}

static void StoreAll(const eeprom_t *eep, uint8_t *mem, uint32_t words, uint16_t V)
{
   uint32_t i;
   for(i = 0; i < words; i++)
      StoreWord(eep, mem, words, i, V);
}

static void Control(eeprom_t *eep, uint8_t *mem, uint32_t words, uint8_t V)
{
   /* The start bit tells how long the address is: the console's EEPROM takes
    * the short commands of a 93C46 in mono mode */
   unsigned bits    = (eep->command >> 9) ? 10 : 6;
   uint32_t address = eep->command & ((1U << bits) - 1);
   unsigned opcode  = 0;
   unsigned special = address >> (bits - 2);
   unsigned length  = 0; /* In bits */

   if(!words)
   {
      eep->done = 1;
      return;
   }

   if((eep->command >> (bits + 2)) == 1)
      opcode = 4 | ((eep->command >> bits) & 3);

   switch(V & 0xF0)
   {
      case CONTROL_READ:
         eep->output = (opcode == 6) ? LoadWord(mem, address & (words - 1)) : 0xFFFF;
         eep->done   = 1;
         length      = 3 + bits + 1 + 16;
         break;
      case CONTROL_WRITE:
         length = 3 + bits + 16;
         if(!eep->unlocked)
            break;
         if(opcode == 5)
            StoreWord(eep, mem, words, address, eep->input);
         else if(opcode == 4 && special == 1)
            StoreAll(eep, mem, words, eep->input);
         break;
      case CONTROL_SHORT:
         length    = 3 + bits;
         eep->done = 0;
         if(opcode == 4 && (special == 0 || special == 3))
            eep->unlocked = special == 3;
         else if(eep->unlocked && opcode == 7)
            StoreWord(eep, mem, words, address, 0xFFFF);
         else if(eep->unlocked && opcode == 4 && special == 2)
            StoreAll(eep, mem, words, 0xFFFF);
         break;
      case CONTROL_PROTECT:
         if(eep == &iEEP)
            eep->protect = 1;
         break;
   }

   eep->end = v30mz_clock + length * SERIAL_BIT;
}

/* The registers are the same for both, port is relative to the first */
static uint8_t EEPRead(const eeprom_t *eep, unsigned port)
{
   switch(port)
   {
      case 0: return eep->output & 0xFF;
      case 1: return eep->output >> 8;
      case 2: return eep->command & 0xFF;
      case 3: return eep->command >> 8;
      case 4:
         if(WSwan_SerialLeft(eep->end))
            /* The controller of cartridges forgets to clear bit 0 */
            return (eep->protect << 7) | ((eep == &EEP) ? eep->done : 0);
         return (eep->protect << 7) | 0x02 | eep->done;
   }
   return 0;
}

static void EEPWrite(eeprom_t *eep, uint8_t *mem, uint32_t words, unsigned port, uint8_t V)
{
   switch(port)
   {
      case 0: eep->input   = (eep->input & 0xFF00) | V; break;
      case 1: eep->input   = (eep->input & 0x00FF) | (V << 8); break;
      case 2: eep->command = (eep->command & 0xFF00) | V; break;
      case 3: eep->command = (eep->command & 0x00FF) | (V << 8); break;
      case 4: Control(eep, mem, words, V); break;
   }
}

uint8_t WSwan_EEPROMRead(uint32_t A)
{
   if(A >= 0xC4)
      return EEPRead(&EEP, A - 0xC4);
   return EEPRead(&iEEP, A - 0xBA);
}

void WSwan_EEPROMWrite(uint32_t A, uint8_t V)
{
   if(A >= 0xC4)
      EEPWrite(&EEP, wsEEPROM, eeprom_size >> 1, A - 0xC4, V);
   else
      EEPWrite(&iEEP, iEEPROM, sizeof(iEEPROM) >> 1, A - 0xBA, V);
}

void WSwan_EEPROMReset(void)
{
   memset(&iEEP, 0, sizeof(iEEP));
   memset(&EEP, 0, sizeof(EEP));
   iEEP.unlocked = 1; /* As the boot ROM leaves it */
}

#define INT16_TO_BCD(A)  ((((((A) % 100) / 10) * 16 + ((A) % 10))) | (((((((A) / 100) % 100) / 10) * 16 + (((A) / 100) % 10))) << 8))

void WSwan_EEPROMInit(const char *Name, const uint16_t BYear, const uint8_t BMonth, const uint8_t BDay, const uint8_t Sex, const uint8_t Blood)
{
   unsigned x;
   uint16_t bcd_BYear;
   size_t name_len = strlen(Name);

   memset(wsEEPROM, 0, 2048);
   memcpy(iEEPROM, iEEPROM_Init, sizeof(iEEPROM_Init));
   memset(iEEPROM + sizeof(iEEPROM_Init), 0xFF, sizeof(iEEPROM) - sizeof(iEEPROM_Init));

   for(x = 0; x < 16; x++)
   {
      uint8_t zechar = 0;

      if(x < name_len)
      {
         int tc = toupper((unsigned char)Name[x]);
         if(tc == ' ') zechar = 0;
         else if(tc >= '0' && tc <= '9') zechar = tc - '0' + 0x1;
         else if(tc >= 'A' && tc <= 'Z') zechar = tc - 'A' + 0xB;
      }
      iEEPROM[0x360 + x] = zechar;
   }

   bcd_BYear      = INT16_TO_BCD(BYear);

   iEEPROM[0x370] = (bcd_BYear >> 8) & 0xFF;
   iEEPROM[0x371] = (bcd_BYear >> 0) & 0xFF;
   iEEPROM[0x372] = mBCD(BMonth);
   iEEPROM[0x373] = mBCD(BDay);
   iEEPROM[0x374] = Sex;
   iEEPROM[0x375] = Blood;
}

int WSwan_EEPROMStateAction(StateMem *sm, int load, int data_only)
{
   uint8_t registers = 1; /* Unless the state is older than they are */
   uint32 left[2];        /* Of transfers under way */
   SFORMAT StateRegs[] =
   {
      SFVARN(iEEP.command, "iEEPROM_Address"),
      SFVARN(EEP.command,  "EEPROM_Address"),
      SFVARN(registers, "Registers"),
      SFARRAY32N(left, 2, "SerialLeft"),
      SFVARN(iEEP.input, "iEEP.input"),
      SFVARN(iEEP.output, "iEEP.output"),
      SFVARN(iEEP.done, "iEEP.done"),
      SFVARN(iEEP.unlocked, "iEEP.unlocked"),
      SFVARN(iEEP.protect, "iEEP.protect"),
      SFVARN(EEP.input, "EEP.input"),
      SFVARN(EEP.output, "EEP.output"),
      SFVARN(EEP.done, "EEP.done"),
      SFVARN(EEP.unlocked, "EEP.unlocked"),
      SFARRAYN(iEEPROM, 0x400, "iEEPROM"),
      SFARRAYN(iEEPROM + 0x400, 0x400, "iEEPROMHi"),
      SFARRAYN(eeprom_size ? wsEEPROM : NULL, eeprom_size, "EEPROM"),
      { 0, 0, 0, 0 }
   };

   if(load)
   {
      registers = 0;
      left[0]   = left[1] = 0;
   }
   else
   {
      left[0] = WSwan_SerialLeft(iEEP.end);
      left[1] = WSwan_SerialLeft(EEP.end);
   }

   if(!MDFNSS_StateAction(sm, load, data_only, StateRegs, "EEPR", false))
      return 0;

   if(load)
   {
      if(!registers)
      {
         /* These read the word at the address, and took writes at any time */
         iEEP.output   = LoadWord(iEEPROM, iEEP.command & 0x1FF);
         EEP.output    = eeprom_size ? LoadWord(wsEEPROM, EEP.command & ((eeprom_size >> 1) - 1)) : 0;
         iEEP.done     = EEP.done     = 1;
         iEEP.unlocked = EEP.unlocked = 1;
         iEEP.protect  = 0;
      }
      iEEP.end      = v30mz_clock + left[0];
      EEP.end       = v30mz_clock + left[1];
      iEEP.done    &= 1;
      iEEP.protect &= 1;
      EEP.done     &= 1;
   }

   return 1;
}
