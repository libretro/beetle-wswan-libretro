/******************************************************************************/
/* Mednafen - Multi-system Emulator                                           */
/******************************************************************************/
/* rtc.c - WonderSwan RTC Emulation
**  Copyright (C) 2014-2020 Mednafen Team
**
** This program is free software; you can redistribute it and/or
** modify it under the terms of the GNU General Public License
** as published by the Free Software Foundation; either version 2
** of the License, or (at your option) any later version.
**
** This program is distributed in the hope that it will be useful,
** but WITHOUT ANY WARRANTY; without even the implied warranty of
** MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
** GNU General Public License for more details.
**
** You should have received a copy of the GNU General Public License
** along with this program; if not, write to the Free Software Foundation, Inc.,
** 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
*/

/*
 RTC utilizing games:
	Dicing Knight
	Dokodemo Hamster 3
	Inuyasha - Kagome no Sengoku Nikki
*/

#include <time.h>
#include <string.h>

#include "wswan.h"
#include "rtc.h"
#include "interrupt.h"
#include "wswan-memory.h"
#include "v30mz.h"

#include "../state.h"
#include "../state_inline.h"

static uint32 ClockCycleCounter;

/* The registers of the Seiko S-3511, by way of the cartridge's mapper */
static uint8 Command;     /* Bit 0 set to read, bits 1-3 select the register */
static uint8 CommandIndex;
static bool Active;       /* There is more to transfer */
static bool Ready;        /* So is Data, once the transfer is over */
static uint32 TransferEnd;
static uint8 Data;
static uint8 Status;
static uint8 Alarm[2];    /* Hour and minute, or the bits of a frequency */
static bool MinuteCarry;  /* A minute has begun since Status was written */
static bool AlarmAsserted;

/* Seconds since 1970, as of the host when the game was loaded and counted from
 * there. 0 if it is not known. */
static uint32 HostTime;

/* What is kept of the chip while the console is off: year, month, day, weekday,
 * hour, minute, second, Status, HostTime in 64 bits, and the alarm */
static uint8 SaveData[RTC_SAVE_SIZE];

/* Of Status */
#define STATUS_FREQUENCY 0x02 /* With STATUS_MINUTE, the first half of each */
#define STATUS_MINUTE    0x08
#define STATUS_ALARM     0x20
#define STATUS_24H       0x40
#define STATUS_WRITABLE  (STATUS_24H | STATUS_ALARM | STATUS_MINUTE | STATUS_FREQUENCY)

/* All fields are BCD. mon and mday are 1-based, as on the hardware. */
typedef struct
{
   uint8 sec;
   uint8 min;
   uint8 hour;
   uint8 wday;
   uint8 mday;
   uint8 mon;
   uint8 year;
} GenericRTC;

static GenericRTC RTC;

#define mBCD8(v) ((uint8)((((v) / 10) << 4) | ((v) % 10)))

/* Increment a BCD value, rolling over to reset_val when thresh is
 * reached. Returns true on rollover. */
static bool BCDInc(uint8 *V, uint8 thresh, uint8 reset_val)
{
   *V = ((*V + 1) & 0x0F) | (*V & 0xF0);
   if((*V & 0x0F) >= 0x0A)
   {
      *V &= 0xF0;
      *V += 0x10;

      if((*V & 0xF0) >= 0xA0)
         *V &= 0x0F;
   }

   if(*V >= thresh)
   {
      *V = reset_val;
      return true;
   }

   return false;
}

static void NextDay(void)
{
   uint8 mday_thresh = 0x32;

   if(RTC.mon == 0x02)
   {
      mday_thresh = 0x29;

      if(((RTC.year & 0x0F) % 4) == ((RTC.year & 0x10) ? 0x02 : 0x00))
         mday_thresh = 0x30;
   }
   else if(RTC.mon == 0x04 || RTC.mon == 0x06 || RTC.mon == 0x09 || RTC.mon == 0x11)
      mday_thresh = 0x31;

   BCDInc(&RTC.wday, 0x07, 0x00);

   if(BCDInc(&RTC.mday, mday_thresh, 0x01))
   {
      if(BCDInc(&RTC.mon, 0x13, 0x01))
         BCDInc(&RTC.year, 0xA0, 0x00);
   }
}

static void NextSecond(void)
{
   bool midnight;

   if(!BCDInc(&RTC.sec, 0x60, 0x00))
      return;

   MinuteCarry = true;
   if(!BCDInc(&RTC.min, 0x60, 0x00))
      return;

   if(Status & STATUS_24H)
      midnight = BCDInc(&RTC.hour, 0x24, 0x00);
   else
   {
      /* Bit 7 is set in the afternoon */
      uint8 pm   = RTC.hour & 0x80;
      uint8 hour = RTC.hour & 0x7F;
      bool noon  = BCDInc(&hour, 0x12, 0x00);

      midnight = noon && pm;
      RTC.hour = hour | (noon ? pm ^ 0x80 : pm);
   }

   if(midnight)
      NextDay();
}

/* To be called when anything in it has changed */
static void UpdateSave(void)
{
   unsigned i;

   SaveData[0] = RTC.year;
   SaveData[1] = RTC.mon;
   SaveData[2] = RTC.mday;
   SaveData[3] = RTC.wday;
   SaveData[4] = RTC.hour;
   SaveData[5] = RTC.min;
   SaveData[6] = RTC.sec;
   SaveData[7] = Status;
   for(i = 0; i < 8; i++)
      SaveData[8 + i] = (i < 4) ? (HostTime >> (i * 8)) & 0xFF : 0;
   SaveData[16] = Alarm[0];
   SaveData[17] = Alarm[1];
}

uint8 *WSwan_RTCSaveData(void)
{
   return SaveData;
}

static bool ValidBCD(uint8 V, uint8 min, uint8 max)
{
   return (V & 0x0F) < 0x0A && V >= min && V <= max;
}

/* Goes on from what the frontend put into the save data, by the time that has
 * passed since */
void WSwan_RTCLoadSave(void)
{
   uint32 saved = SaveData[8] | (SaveData[9] << 8)
      | ((uint32)SaveData[10] << 16) | ((uint32)SaveData[11] << 24);
   uint32 left  = (HostTime > saved) ? HostTime - saved : 0;
   bool format  = (SaveData[7] & STATUS_24H) != 0;

   if(saved && !(SaveData[12] | SaveData[13] | SaveData[14] | SaveData[15])
         && ValidBCD(SaveData[0], 0x00, 0x99) && ValidBCD(SaveData[1], 0x01, 0x12)
         && ValidBCD(SaveData[2], 0x01, 0x31) && ValidBCD(SaveData[3], 0x00, 0x06)
         && ValidBCD(SaveData[4] & (format ? 0xFF : 0x7F), 0x00, format ? 0x23 : 0x11)
         && ValidBCD(SaveData[5], 0x00, 0x59) && ValidBCD(SaveData[6], 0x00, 0x59))
   {
      RTC.year = SaveData[0];
      RTC.mon  = SaveData[1];
      RTC.mday = SaveData[2];
      RTC.wday = SaveData[3];
      RTC.hour = SaveData[4];
      RTC.min  = SaveData[5];
      RTC.sec  = SaveData[6];
      Status   = SaveData[7] & STATUS_WRITABLE;
      Alarm[0] = SaveData[16];
      Alarm[1] = SaveData[17];

      for(; left >= 86400; left -= 86400)
         NextDay();
      while(left--)
         NextSecond();
      MinuteCarry = false;
   }

   UpdateSave();
}

static void ResetRegisters(void)
{
   memset(&RTC, 0, sizeof(RTC));
   RTC.mday = 0x01;
   RTC.mon  = 0x01;
   Status   = 0;
   Alarm[0] = Alarm[1] = 0;
   UpdateSave();
}

/* Returns the register that the command is about to transfer and moves on to
 * the next, which clears Active after the last. NULL if there is none. */
static uint8 *NextRegister(void)
{
   uint8 *reg = NULL;
   unsigned count;
   unsigned index = CommandIndex;

   switch(Command & 0x0E)
   {
      case 0x02: count = 1; reg = &Status; break;
      case 0x06: index += 4; /* Fall through: hour, minute and second alone */
      case 0x04:
         count = 7;
         switch(index)
         {
            case 0: reg = &RTC.year; break;
            case 1: reg = &RTC.mon; break;
            case 2: reg = &RTC.mday; break;
            case 3: reg = &RTC.wday; break;
            case 4: reg = &RTC.hour; break;
            case 5: reg = &RTC.min; break;
            case 6: reg = &RTC.sec; break;
         }
         break;
      case 0x08: count = 2; reg = (index < 2) ? &Alarm[index] : NULL; break;
      case 0x0A: count = 2; break; /* For tests of the chip */
      default:   return NULL; /* Never ends */
   }

   CommandIndex++;
   if(++index >= count)
      Active = false;

   return reg;
}

/* A command, or a byte of data */
static void StartTransfer(unsigned bytes)
{
   TransferEnd = v30mz_clock + bytes * 8 * SERIAL_BIT;
}

static void Fetch(void)
{
   const uint8 *reg = NextRegister();

   Data = reg ? *reg : 0xFF;
}

static void Store(void)
{
   uint8 *reg = NextRegister();

   if(reg == &Status)
   {
      Status      = Data & STATUS_WRITABLE;
      MinuteCarry = false;
   }
   else if(reg == &RTC.sec)
      RTC.sec = Data & 0x7F;
   else if(reg)
      *reg = Data;

   UpdateSave();
}

void WSwan_RTCWrite(uint32 A, uint8 V)
{
   if(A == 0xCA)
   {
      Command      = V & 0x0F;
      CommandIndex = 0;
      Active       = (V & 0x10) != 0;
      Ready        = Active;

      if(!Active)
         return;

      StartTransfer((Command & 0x0E) ? 2 : 1);

      if(!(Command & 0x0E))
      {
         ResetRegisters();
         Active = false;
      }
      else if(Command & 0x01)
         Fetch();
      else
         Store(); /* The first is what was in the data port before */
   }
   else if(A == 0xCB)
   {
      Data = V;

      if(!Active)
         Ready = false;
      else if(!(Command & 0x01))
      {
         StartTransfer(1);
         Store();
      }
   }
}

uint8 WSwan_RTCRead(uint32 A)
{
   uint8 ret;

   if(A == 0xCA)
   {
      if(WSwan_SerialLeft(TransferEnd))
         return Command | 0x10;
      return Command | (Active ? 0x10 : 0x00) | (Ready ? 0x80 : 0x00);
   }

   ret = Data;
   if(!Active)
      Ready = false;
   else if(Command & 0x01)
   {
      StartTransfer(1);
      Fetch();
   }

   return ret;
}

/* The level of the interrupt line */
static bool AlarmLine(void)
{
   if(Status & STATUS_MINUTE)
      return (Status & STATUS_FREQUENCY) ? RTC.sec < 0x30 : MinuteCarry;

   if(Status & STATUS_FREQUENCY)
   {
      /* Out of 32768 a second */
      uint32 count = ClockCycleCounter / 375 * 4;
      return (((count << 1) ^ 0xFFFF) & (Alarm[0] | (Alarm[1] << 8))) != 0;
   }

   if(Status & STATUS_ALARM)
   {
      uint8 mask = (Status & STATUS_24H) ? 0x3F : 0xBF;
      return !((RTC.hour ^ Alarm[0]) & mask) && !((RTC.min ^ Alarm[1]) & 0x7F);
   }

   return false;
}

void WSwan_RTCClock(uint32 cycles)
{
   ClockCycleCounter += cycles;

   while(ClockCycleCounter >= 3072000)
   {
      ClockCycleCounter -= 3072000;
      NextSecond();
      if(HostTime)
         HostTime++;
      UpdateSave();
   }

   if(AlarmLine() != AlarmAsserted)
   {
      AlarmAsserted = !AlarmAsserted;
      WSwan_InterruptAssert(WSINT_RTC_ALARM, AlarmAsserted);
   }
}

/* Called once at game load; seeds the emulated RTC from the host
 * clock. Everything afterwards advances only by emulated cycles,
 * so runahead/netplay/movies stay deterministic within a session. */
void WSwan_RTCInit(void)
{
   time_t long_time = time(NULL);
   struct tm *toom  = localtime(&long_time);

   RTC.sec  = 0x00;
   RTC.min  = 0x00;
   RTC.hour = 0x00;
   RTC.wday = 0x00;
   RTC.mday = 0x01;
   RTC.mon  = 0x01;
   RTC.year = 0x00;

   if(toom)
   {
      RTC.sec  = mBCD8(toom->tm_sec >= 60 ? 59 : toom->tm_sec);
      RTC.min  = mBCD8(toom->tm_min);
      RTC.hour = mBCD8(toom->tm_hour);
      RTC.wday = mBCD8(toom->tm_wday);
      RTC.mday = mBCD8(toom->tm_mday);
      RTC.mon  = mBCD8(toom->tm_mon + 1);
      RTC.year = mBCD8(toom->tm_year % 100);
   }

   /* The clock is running and was set */
   Status      = STATUS_24H;
   Alarm[0]    = Alarm[1] = 0;
   MinuteCarry = false;

   ClockCycleCounter = 0;

   HostTime = (long_time > 0) ? (uint32)long_time : 0;
   UpdateSave();
}

/* The chip has a battery and runs on */
void WSwan_RTCReset(void)
{
   Command       = 0x00;
   CommandIndex  = 0;
   Active        = false;
   Ready         = false;
   Data          = 0xFF;
   AlarmAsserted = false;
   TransferEnd   = v30mz_clock;
}

int WSwan_RTCStateAction(StateMem *sm, int load, int data_only)
{
   uint32 left = load ? 0 : WSwan_SerialLeft(TransferEnd);
   SFORMAT StateRegs[] =
   {
      SFVARN(RTC.sec, "RTC.sec"),
      SFVARN(RTC.min, "RTC.min"),
      SFVARN(RTC.hour, "RTC.hour"),
      SFVARN(RTC.wday, "RTC.wday"),
      SFVARN(RTC.mday, "RTC.mday"),
      SFVARN(RTC.mon, "RTC.mon"),
      SFVARN(RTC.year, "RTC.year"),

      SFVARN(ClockCycleCounter, "ClockCycleCounter"),

      SFVARN(Command, "Command"),
      SFVARN(CommandIndex, "CommandIndex"),
      SFVARN_BOOL(Active, "Active"),
      SFVARN_BOOL(Ready, "Ready"),
      SFVARN(left, "SerialLeft"),
      SFVARN(Data, "Data"),
      SFVARN(Status, "Status"),
      SFARRAYN(Alarm, sizeof(Alarm), "Alarm"),
      SFVARN_BOOL(MinuteCarry, "MinuteCarry"),
      SFVARN_BOOL(AlarmAsserted, "AlarmAsserted"),
      SFVARN(HostTime, "HostTime"),
      { 0, 0, 0, 0 }
   };

   /* Missing from older states */
   if(load)
   {
      Active        = false;
      Ready         = false;
      Data          = 0xFF;
      Status        = STATUS_24H;
      Alarm[0]      = Alarm[1] = 0;
      MinuteCarry   = false;
      AlarmAsserted = false;
      HostTime      = 0;
   }

   if(!MDFNSS_StateAction(sm, load, data_only, StateRegs, "RTC", false))
      return 0;

   if(load)
   {
      Command    &= 0x0F;
      TransferEnd = v30mz_clock + left;
      UpdateSave();
   }

   return 1;
}
