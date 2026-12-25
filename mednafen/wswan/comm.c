/* Mednafen - Multi-system Emulator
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

/* WonderSwan serial port, and the Communication Cable that joins two units.
 *
 * The port is a UART, 8N1 at 9600 or 38400 baud, with a one-byte buffer in
 * each direction. Its two interrupts are levels: send-ready while the port is
 * on and the send buffer is empty, receive-ready while a byte is waiting.
 *
 * The cable is the frontend's link bus (RETRO_ENVIRONMENT_GET_LINK_INTERFACE)
 * with protocol "ws-sio", defined by RetroXR's fork of this core. A message is
 * one byte off the wire, stamped at the tick its stop bit leaves the sender,
 * and the receiver latches it at that tick on its own clock. Both ends run
 * their own baud clock, so nothing else has to cross.
 *
 * A tick is a CPU cycle, 3072000 a second. While the port is attached every
 * retro_run covers COMM_SPAN_LINES lines, and the CPU stops where a grant
 * ends, where a byte lands and where one has been sent. A byte takes at least
 * BYTE_FAST ticks to leave, which is how far ahead the port can promise to
 * send nothing without delaying anything.
 *
 * With nothing cabled, a byte written is gone by the next scanline and
 * nothing is ever received. */

#include <string.h>

#include <libretro.h>

#include "wswan.h"
#include "interrupt.h"
#include "comm.h"
#include "v30mz.h"

#include "../state_inline.h"

#define CONTROL_ENABLE  0x80
#define CONTROL_FAST    0x40
#define CONTROL_CLEAR   0x20 /* written: clears the overrun flag */

#define STATUS_SEND_EMPTY 0x04
#define STATUS_OVERRUN    0x02
#define STATUS_RECV_FULL  0x01

#define LINK_CLOCK      3072000
#define LINK_SPAN       (COMM_SPAN_LINES * 256)
#define LINK_MAX_PORTS  2

/* Ten bits at 9600 and at 38400 baud */
#define BYTE_SLOW       3200
#define BYTE_FAST       800

/* Received bytes whose tick the CPU has not reached. A grant covers one or
 * two; more than fit stay on the bus until there is room. */
#define LANDING_MAX     4

typedef struct
{
   uint64 tick;
   uint8 value;
} landing_t;

static uint8 Control;
static uint8 SendBuf, RecvBuf;
static bool SendLatched, RecvLatched;
static bool Overrun;

static bool Sending;         /* SendBuf is on the wire */
static uint64 SendDone;      /* tick at which the latest byte has left it */
static uint64 LinkNow;       /* tick up to which the CPU was given cycles */

/* Valid within a retro_run. Every byte that lands in it is applied by its
 * end, so none of this is part of a state. */
static uint64 LinkGrant;
static uint64 LinkFrameEnd;
static bool LinkInFrame;
static bool LinkCabled;
static unsigned LandingCount;
static landing_t Landing[LANDING_MAX];

static struct retro_link_interface Link;
static retro_link_port_t *LinkPort;

static const struct retro_link_port_info LinkPortInfo =
{
   0, RETRO_LINK_PROTOCOL_WS_SIO, "Communication Cable",
   LINK_CLOCK, LINK_MAX_PORTS, 0, 0
};

static const struct retro_link_port_info *const LinkPortList[] =
{
   &LinkPortInfo, NULL
};

/* Where the CPU is: v30mz_ICount is what it has left to run, or negative by
 * what its last instruction ran over. */
static uint64 LinkTick(void)
{
   return LinkNow - (int64)v30mz_ICount;
}

void Comm_UpdateInterrupts(void)
{
   WSwan_InterruptAssert(WSINT_SERIAL_SEND, (Control & CONTROL_ENABLE) && !SendLatched);
   WSwan_InterruptAssert(WSINT_SERIAL_RECV, RecvLatched);
}

static void Receive(uint8 value)
{
   if(!(Control & CONTROL_ENABLE))
      return;

   if(RecvLatched)
   {
      /* The byte waiting is kept, the new one is lost */
      Overrun = true;
      return;
   }

   RecvBuf     = value;
   RecvLatched = true;
   Comm_UpdateInterrupts();
}

/* Takes what the latest grant made receivable */
static void TakeMessages(void)
{
   while(LandingCount < LANDING_MAX)
   {
      uint64_t tick;
      size_t len;
      const uint8 *msg = (const uint8*)Link.peek(LinkPort, &tick, NULL, &len);

      if(!msg)
         break;

      if(len == 1 && LinkCabled)
      {
         Landing[LandingCount].tick  = tick;
         Landing[LandingCount].value = msg[0];
         LandingCount++;
      }

      Link.recv_msg(LinkPort, NULL, NULL, NULL, NULL);
   }
}

static void Advance(uint64 local)
{
   /* No byte can start to leave before the latest one has */
   uint64 promise = ((SendDone > local) ? SendDone : local) + BYTE_FAST;
   uint64 request = (promise < LinkFrameEnd) ? promise : LinkFrameEnd;

   LinkGrant = Link.advance(LinkPort, local, promise, request, NULL);
   TakeMessages();
}

/* Does everything that is due where the CPU stands, and gets a grant beyond
 * it. An instruction that ran past the grant counts as stopped there. */
static void CatchUp(void)
{
   uint64 now = LinkTick();

   for(;;)
   {
      if(Sending && now >= SendDone)
      {
         Sending     = false;
         SendLatched = false;
         Comm_UpdateInterrupts();
      }

      while(LandingCount && Landing[0].tick <= now)
      {
         uint8 value = Landing[0].value;

         LandingCount--;
         memmove(&Landing[0], &Landing[1], LandingCount * sizeof(Landing[0]));
         Receive(value);
         TakeMessages();
      }

      /* Also false for RETRO_LINK_UNBOUNDED */
      if(now < LinkGrant || LinkGrant >= LinkFrameEnd)
         break;

      Advance(LinkGrant);
   }
}

void Comm_Execute(int cycles)
{
   uint64 end;

   if(!LinkInFrame)
   {
      v30mz_execute(cycles);
      return;
   }

   end = LinkNow + cycles;

   while(LinkNow < end)
   {
      uint64 stop = end;
      uint64 now;
      uint64 from = LinkNow;

      CatchUp();
      now = LinkTick();

      if(LinkGrant < stop && LinkGrant > now)
         stop = LinkGrant;
      if(LandingCount && Landing[0].tick < stop)
         stop = Landing[0].tick;
      if(Sending && SendDone < stop)
         stop = SendDone;

      /* An instruction can end past more than one of these */
      if(stop < from)
         stop = from + 1;

      LinkNow = stop;
      v30mz_execute((int)(stop - from));
   }

   CatchUp();
}

bool Comm_LinkAttach(retro_environment_t environ_cb)
{
   memset(&Link, 0, sizeof(Link));
   Link.interface_version = RETRO_LINK_INTERFACE_VERSION;
   Link.ports             = LinkPortList;
   LinkPort               = NULL;

   if(environ_cb(RETRO_ENVIRONMENT_GET_LINK_INTERFACE, &Link))
      LinkPort = Link.attach(0, RETRO_LINK_PROTOCOL_WS_SIO, LINK_CLOCK);

   LinkNow  = 0;
   SendDone = 0;
   return LinkPort != NULL;
}

void Comm_LinkDetach(void)
{
   if(LinkPort)
      Link.detach(LinkPort);
   LinkPort = NULL;
}

bool Comm_LinkAttached(void)
{
   return LinkPort != NULL;
}

void Comm_LinkFrameStart(void)
{
   unsigned count = 0;

   LinkFrameEnd = LinkNow + LINK_SPAN;
   LinkInFrame  = true;
   LandingCount = 0;

   /* Membership only changes between frames */
   LinkCabled   = Link.peers(LinkPort, &count) >= 0 && count == LINK_MAX_PORTS;

   Advance(LinkNow);
}

void Comm_LinkFrameEnd(void)
{
   uint64 promise = ((SendDone > LinkFrameEnd) ? SendDone : LinkFrameEnd) + BYTE_FAST;

   Link.advance(LinkPort, LinkFrameEnd, promise, LinkFrameEnd, NULL);
   LinkInFrame    = false;
}

void Comm_Reset(void)
{
   SendBuf = 0x00;
   RecvBuf = 0x00;

   SendLatched = false;
   RecvLatched = false;
   Overrun     = false;

   /* A byte on the wire still arrives, and SendDone keeps the next one
    * behind it. The clock runs on: the unit is still on its cable. */
   Sending = false;

   Control = 0x00;

   Comm_UpdateInterrupts();
}

/* Called once per scanline from wsExecuteLine(). */
void Comm_Process(void)
{
   if(SendLatched && !Sending && (Control & CONTROL_ENABLE))
   {
      /* Nobody is listening; the byte leaves the shift register
       * immediately. */
      SendLatched = false;
      Comm_UpdateInterrupts();
   }
}

uint8 Comm_Read(uint8 A)
{
   if(A == 0xB1)
   {
      RecvLatched = false;
      Comm_UpdateInterrupts();

      return(RecvBuf);
   }
   else if(A == 0xB3)
   {
      uint8 ret = Control & (CONTROL_ENABLE | CONTROL_FAST);

      if((Control & CONTROL_ENABLE) && !SendLatched)
         ret |= STATUS_SEND_EMPTY;

      if(Overrun)
         ret |= STATUS_OVERRUN;

      if(RecvLatched)
         ret |= STATUS_RECV_FULL;

      return(ret);
   }

   return(0x00);
}

void Comm_Write(uint8 A, uint8 V)
{
   if(A == 0xB1)
   {
      if((Control & CONTROL_ENABLE) && !SendLatched)
      {
         SendBuf     = V;
         SendLatched = true;

         if(LinkInFrame && LinkCabled)
         {
            uint64 start = LinkTick();

            if(start < SendDone)
               start = SendDone;

            Sending  = true;
            SendDone = start + ((Control & CONTROL_FAST) ? BYTE_FAST : BYTE_SLOW);
            Link.send_msg(LinkPort, SendDone, RETRO_LINK_BROADCAST, &SendBuf, 1);
         }

         Comm_UpdateInterrupts();
      }
   }
   else if(A == 0xB3)
   {
      Control = V & 0xF0;

      if(V & CONTROL_CLEAR)
         Overrun = false;

      /* Switching the port off empties the receive buffer */
      if(!(V & CONTROL_ENABLE))
      {
         RecvLatched = false;
         Overrun     = false;
      }

      Comm_UpdateInterrupts();
   }
}

int Comm_StateAction(StateMem *sm, int load, int data_only)
{
   SFORMAT StateRegs[] =
   {
      SFVARN(SendBuf, "SendBuf"),
      SFVARN(RecvBuf, "RecvBuf"),

      SFVARN_BOOL(SendLatched, "SendLatched"),
      SFVARN_BOOL(RecvLatched, "RecvLatched"),

      SFVARN(Control, "Control"),

      SFVARN_BOOL(Overrun, "Overrun"),
      SFVARN_BOOL(Sending, "Sending"),
      SFVARN(SendDone, "SendDone"),
      SFVARN(LinkNow, "LinkNow"),
      { 0, 0, 0, 0 }
   };

   if(load)
   {
      /* Missing from older states */
      Overrun  = false;
      Sending  = false;
      SendDone = 0;
      LinkNow  = 0;
   }

   if(!MDFNSS_StateAction(sm, load, data_only, StateRegs, "COMM", false))
      return 0;

   if(load)
   {
      /* Keeps ticks far from wrapping, and a byte's time bounded */
      LinkNow &= ((uint64)1 << 62) - 1;
      if(SendDone > LinkNow + 2 * BYTE_SLOW)
         SendDone = LinkNow + 2 * BYTE_SLOW;
      /* Without a cable nothing would ever finish it */
      if(!LinkPort)
         Sending = false;
   }

   return 1;
}
