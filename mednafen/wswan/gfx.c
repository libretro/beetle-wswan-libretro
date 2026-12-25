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

#include <string.h>

#include "wswan.h"
#include "gfx.h"
#include "interrupt.h"
#include "wswan-memory.h"
#include "v30mz.h"
#include "rtc.h"
#include "comm.h"
#include "../video.h"
#include "../state_inline.h"

static uint32 wsMonoPal[16][4];
static uint32 wsColors[8];
static uint16 wsCols[256];           /* Color mode palettes, 4 bits per component */

static uint32 ColorMapG[16];
static uint32 ColorMap[4096];
static uint32 ColorMapC[256];        /* wsCols in the output format */

static uint8 wsLine;                 /*current scanline*/
static uint8 NextLine;               /*first line of this frame not yet drawn*/
static uint8 LineBegun;              /*the interrupts at the start of wsLine were raised*/

static uint8 SpriteTable[2][0x80][4];
static uint32 SpriteCountCache[2];
static bool FrameWhichActive;

/* The active sprites on each line, of which only the first 32 are displayed.
 * They are drawn from last to first. Built when the first line that shows
 * sprites is drawn. */
#define LINE_SPRITES_MAX 32
static uint8 LineSprites[144][LINE_SPRITES_MAX];
static uint8 LineSpriteCount[144];
static bool LineSpritesValid;
static uint8 DispControl;
static uint8 BGColor;
static uint8 LineCompare;
static uint8 SPRBase;
static uint8 SpriteStart, SpriteCount;
static uint8 FGBGLoc;
static uint8 FGWindow[4];            /* x0, y0, x1, y1, inclusive */
static uint8 SPRWindow[4];

static uint8 BGXScroll, BGYScroll;
static uint8 FGXScroll, FGYScroll;
static uint8 LCDControl, LCDIcons;
static uint8 LCDVtotal;

static uint8 BTimerControl;
static uint16 HBTimerPeriod;
static uint16 VBTimerPeriod;

static uint16 HBCounter, VBCounter;
static uint8 VideoMode;
static uint8 LCDVsync;               /* Port 0x17, only kept */
static uint8 TestControl;            /* Port 0xA3, whose bits are only kept */

/* Decoded tile rows of eight one-byte pixels, for both tile banks, as
 * stored and flipped horizontally. */
static uint64 TileCache[2][1024 * 8];
static uint8 TileValid[1024];

/* A byte's bits as eight one-byte pixels, leftmost first and last */
static uint64 Spread[2][256];

static int wsVMode;                  /* Bits 5-7 of port 0x60, or 0 in mono mode */

/* Modes 6 and 7 use 4bpp tiles at 0x4000, the others 2bpp tiles at 0x2000 */
void WSWan_TCacheInvalidByAddr(uint32 ws_offset)
{
   if(wsVMode >= 6)
   {
      if(ws_offset >= 0x4000 && ws_offset < 0xC000)
         TileValid[(ws_offset - 0x4000) >> 5] = false;
   }
   else if(ws_offset >= 0x2000 && ws_offset < 0x6000)
      TileValid[(ws_offset - 0x2000) >> 4] = false;
}

bool WSwan_GfxColorMode(void)
{
   return (VideoMode & 0x80) != 0;
}

static void wsSetVideo(uint8 mode, bool force)
{
   int number = (mode & 0x80) ? (mode >> 5) : 0;

   if((number != wsVMode) || force)
   {
      wsVMode = number;
      memset(TileValid, 0, sizeof(TileValid));
   }
}

void wsMakeTiles(void)
{
   unsigned i, x;

   for(i = 0; i < 256; i++)
   {
      uint8 pixels[2][8];

      for(x = 0; x < 8; x++)
         pixels[0][x] = pixels[1][7 - x] = (i >> (7 - x)) & 1;

      memcpy(&Spread[0][i], pixels[0], 8);
      memcpy(&Spread[1][i], pixels[1], 8);
   }
}

static void DecodeTile(uint32 tile)
{
   unsigned line, x;
   uint64 *row  = &TileCache[0][tile << 3];
   uint64 *flip = &TileCache[1][tile << 3];

   if(wsVMode == 7) /* 4bpp packed */
   {
      const uint8 *src = &wsRAM[0x4000 + (tile << 5)];

      for(line = 0; line < 8; line++, src += 4)
      {
         uint8 pixels[2][8];

         for(x = 0; x < 4; x++)
         {
            pixels[0][x * 2]     = pixels[1][7 - x * 2] = src[x] >> 4;
            pixels[0][x * 2 + 1] = pixels[1][6 - x * 2] = src[x] & 0xF;
         }

         memcpy(&row[line],  pixels[0], 8);
         memcpy(&flip[line], pixels[1], 8);
      }
   }
   else if(wsVMode == 6) /* 4bpp planar */
   {
      const uint8 *src = &wsRAM[0x4000 + (tile << 5)];

      for(line = 0; line < 8; line++, src += 4)
      {
         row[line]  =  Spread[0][src[0]]       | (Spread[0][src[1]] << 1)
                    | (Spread[0][src[2]] << 2) | (Spread[0][src[3]] << 3);
         flip[line] =  Spread[1][src[0]]       | (Spread[1][src[1]] << 1)
                    | (Spread[1][src[2]] << 2) | (Spread[1][src[3]] << 3);
      }
   }
   else /* 2bpp planar */
   {
      const uint8 *src = &wsRAM[0x2000 + (tile << 4)];

      for(line = 0; line < 8; line++, src += 2)
      {
         row[line]  = Spread[0][src[0]] | (Spread[0][src[1]] << 1);
         flip[line] = Spread[1][src[0]] | (Spread[1][src[1]] << 1);
      }
   }

   TileValid[tile] = true;
}

/* Returns the eight pixels of a tile row */
static INLINE uint64 wsGetTile(uint32 number, uint32 line, int flipv, int fliph, int bank)
{
   /* The second bank does not exist in mono mode */
   if(bank && wsVMode)
      number += 512;

   if(!TileValid[number])
      DecodeTile(number);

   if(flipv)
      line = 7 - line;

   return TileCache[fliph != 0][(number << 3) + line];
}

void WSwan_GfxWSCPaletteRAMWrite(uint32 ws_offset)
{
   uint32 entry     = (ws_offset & 0x1FE) >> 1;

   ws_offset       &= 0xFFFE;
   wsCols[entry]    = wsRAM[ws_offset] | ((wsRAM[ws_offset + 1] & 0x0F) << 8);
   ColorMapC[entry] = ColorMap[wsCols[entry]];
}

void WSwan_GfxWrite(uint32 A, uint8 V)
{
   if(A >= 0x1C && A <= 0x1F)
   {
      wsColors[(A - 0x1C) * 2 + 0] = 0xF - (V & 0xf);
      wsColors[(A - 0x1C) * 2 + 1] = 0xF - (V >> 4);
   }
   else if(A >= 0x20 && A <= 0x3F)
   {
      /* Color 0 of the palettes where it is transparent stays 0 */
      if((A & 0x9) != 0x8)
         wsMonoPal[(A - 0x20) >> 1][((A & 0x1) << 1) + 0] = V&7;
      wsMonoPal[(A - 0x20) >> 1][((A & 0x1) << 1) | 1] = (V>>4)&7;
   }
   else switch(A)
   {
      case 0x00: DispControl = V & 0x3F; break;
      case 0x01: BGColor = V; break;
      case 0x03: LineCompare = V; break;
      case 0x04: SPRBase = V & 0x3F; break;
      case 0x05: SpriteStart = V & 0x7F; break;
      case 0x06: SpriteCount = V; break;
      case 0x07: FGBGLoc = V; break;
      case 0x08: FGWindow[0] = V; break;
      case 0x09: FGWindow[1] = V; break;
      case 0x0A: FGWindow[2] = V; break;
      case 0x0B: FGWindow[3] = V; break;
      case 0x0C: SPRWindow[0] = V; break;
      case 0x0D: SPRWindow[1] = V; break;
      case 0x0E: SPRWindow[2] = V; break;
      case 0x0F: SPRWindow[3] = V; break;
      case 0x10: BGXScroll = V; break;
      case 0x11: BGYScroll = V; break;
      case 0x12: FGXScroll = V; break;
      case 0x13: FGYScroll = V; break;

      case 0x14: LCDControl = V; break;
      case 0x15: LCDIcons = V & 0x3F; break;
      case 0x16: LCDVtotal = V; break;
      case 0x17: LCDVsync = V; break;
      case 0x60: VideoMode = V; wsSetVideo(V, false);  break;

      case 0xa2: BTimerControl = V & 0x0F;  break;
      case 0xa3: TestControl = V & 0x0F; break;
      /* Each half goes to the counter as well */
      case 0xa4:
         HBTimerPeriod = (HBTimerPeriod & 0xFF00) | V;
         HBCounter     = (HBCounter & 0xFF00) | V;
         break;
      case 0xa5:
         HBTimerPeriod = (HBTimerPeriod & 0x00FF) | (V << 8);
         HBCounter     = (HBCounter & 0x00FF) | (V << 8);
         break;
      case 0xa6:
         VBTimerPeriod = (VBTimerPeriod & 0xFF00) | V;
         VBCounter     = (VBCounter & 0xFF00) | V;
         break;
      case 0xa7:
         VBTimerPeriod = (VBTimerPeriod & 0x00FF) | (V << 8);
         VBCounter     = (VBCounter & 0x00FF) | (V << 8);
         break;
   }
}

uint8 WSwan_GfxRead(uint32 A)
{
   if(A >= 0x1C && A <= 0x1F)
   {
      uint8 ret = 0;

      ret |= 0xF - wsColors[(A - 0x1C) * 2 + 0];
      ret |= (0xF - wsColors[(A - 0x1C) * 2 + 1]) << 4;

      return(ret);
   }
   else if(A >= 0x20 && A <= 0x3F)
      return wsMonoPal[(A - 0x20) >> 1][((A & 0x1) << 1) + 0] | (wsMonoPal[(A - 0x20) >> 1][((A & 0x1) << 1) | 1] << 4);
   else switch(A)
   {
      case 0x00: return(DispControl);
      case 0x01: return(BGColor & (wsVMode ? 0xFF : 0x07));
      case 0x02: return(wsLine);
      case 0x03: return(LineCompare);
      case 0x04: return(SPRBase & (wsVMode ? 0x3F : 0x1F));
      case 0x05: return(SpriteStart);
      case 0x06: return(SpriteCount);
      case 0x07: return(FGBGLoc & (wsVMode ? 0xFF : 0x77));
      case 0x08: return(FGWindow[0]);
      case 0x09: return(FGWindow[1]);
      case 0x0A: return(FGWindow[2]);
      case 0x0B: return(FGWindow[3]);
      case 0x0C: return(SPRWindow[0]);
      case 0x0D: return(SPRWindow[1]);
      case 0x0E: return(SPRWindow[2]);
      case 0x0F: return(SPRWindow[3]);
      case 0x10: return(BGXScroll);
      case 0x11: return(BGYScroll);
      case 0x12: return(FGXScroll);
      case 0x13: return(FGYScroll);
      case 0x14: return(LCDControl);
      case 0x15: return(LCDIcons);
      case 0x16: return(LCDVtotal);
      case 0x17: return(LCDVsync);
      case 0x60: return(VideoMode);
      case 0xa2: return(BTimerControl);
      case 0xa3: return(TestControl);
      case 0xa4: return((HBTimerPeriod >> 0) & 0xFF);
      case 0xa5: return((HBTimerPeriod >> 8) & 0xFF);
      case 0xa6: return((VBTimerPeriod >> 0) & 0xFF);
      case 0xa7: return((VBTimerPeriod >> 8) & 0xFF);
      case 0xa8: return((HBCounter >> 0) & 0xFF);
      case 0xa9: return((HBCounter >> 8) & 0xFF);
      case 0xaa: return((VBCounter >> 0) & 0xFF);
      case 0xab: return((VBCounter >> 8) & 0xFF);
      default: break;
   }

   return 0;
}

/* A line is composited eight pixels at a time, in the byte lanes of a uint64.
 * A pixel is its color index, plus the palette number in bits 4-7 in color
 * modes. Masks have all bits of a selected pixel's lane set. */
#define LANES(byte) ((uint64)(byte) * (((uint64)0x01010101 << 32) | 0x01010101))

/* Pixels start 7 into the line so that tiles can overlap its edges */
#define LINE_START 7
#define LINE_SIZE  256

/* Selects the pixels that are not color 0 */
static INLINE uint64 OpaqueMask(uint64 tile)
{
   uint64 high = (tile + LANES(0x7F)) & LANES(0x80);
   return high | (high - (high >> 7));
}

/* Applies a palette to the pixels of a tile */
static INLINE uint64 TilePixels(uint64 tile, uint32 palette)
{
   const uint32 *entry;
   uint64 low, high;

   if(wsVMode)
      return tile | LANES(palette << 4);

   entry = wsMonoPal[palette];
   low   = OpaqueMask(tile & LANES(1));
   high  = OpaqueMask(tile & LANES(2));

   return (((LANES(wsColors[entry[0]]) & ~low) | (LANES(wsColors[entry[1]]) & low)) & ~high)
        | (((LANES(wsColors[entry[2]]) & ~low) | (LANES(wsColors[entry[3]]) & low)) &  high);
}

/* Color 0 is only solid in the first half of the 2bpp palettes */
#define SOLID(palette) (!(wsVMode & 2) && !((palette) & 4))

/* Selects the pixels of the line within a window, or those that are not. If
 * the corners are swapped, nothing is within it, but what is between them does
 * not count as outside either. window has the corners x0, y0, x1 and y1. */
static void MakeWindow(uint8 *mask, const uint8 *window, bool outside)
{
   int x0 = window[0], y0 = window[1];
   int x1 = window[2], y1 = window[3];

   if(outside)
   {
      if(x0 > x1)
      {
         x0 = window[2];
         x1 = window[0];
      }
      if(y0 > y1)
      {
         y0 = window[3];
         y1 = window[1];
      }
   }

   memset(mask, outside ? 0xFF : 0, LINE_SIZE);

   if(x1 > 223)
      x1 = 223;
   if(wsLine >= y0 && wsLine <= y1 && x0 <= x1)
      memset(mask + LINE_START + x0, outside ? 0 : 0xFF, x1 - x0 + 1);
}

/* window and drawn may be NULL. The latter receives the mask of the pixels
 * that were drawn. */
static void DrawLayer(uint8 *out, uint32 map, uint32 xscroll, uint32 yscroll,
      const uint8 *window, uint8 *drawn)
{
   unsigned x;
   uint32 y             = (wsLine + yscroll) & 0xFF;
   const uint8 *row_map = &wsRAM[(map << 11) + ((y >> 3) << 6)];
   uint32 column        = xscroll >> 3;
   unsigned start       = LINE_START - (xscroll & 7);

   for(x = start; x < start + 29 * 8; x += 8)
   {
      uint32 entry   = row_map[column << 1] | (row_map[(column << 1) + 1] << 8);
      uint32 palette = (entry >> 9) & 15;
      uint64 tile    = wsGetTile(entry & 0x1FF, y & 7, entry & 0x8000,
            entry & 0x4000, entry & 0x2000);
      uint64 mask    = SOLID(palette) ? ~(uint64)0 : OpaqueMask(tile);
      uint64 pixels;

      if(window)
      {
         memcpy(&pixels, window + x, 8);
         mask &= pixels;
      }

      if(mask)
      {
         memcpy(&pixels, out + x, 8);
         pixels = (pixels & ~mask) | (TilePixels(tile, palette) & mask);
         memcpy(out + x, &pixels, 8);

         if(drawn)
            memcpy(drawn + x, &mask, 8);
      }

      column = (column + 1) & 31;
   }
}

static void FindLineSprites(void)
{
   int h, y;
   int count = SpriteCountCache[FrameWhichActive];

   memset(LineSpriteCount, 0, sizeof(LineSpriteCount));

   for(h = 0; h < count; h++)
   {
      const uint8 *sprite = SpriteTable[FrameWhichActive][h];
      int ys              = sprite[2];
      int end;

      if(ys > 150)
         ys = (int8)ys;
      end = (ys + 8 < 144) ? ys + 8 : 144;

      for(y = (ys > 0) ? ys : 0; y < end; y++)
         if(LineSpriteCount[y] < LINE_SPRITES_MAX)
            LineSprites[y][LineSpriteCount[y]++] = h;
   }

   LineSpritesValid = true;
}

static void DrawSprites(uint8 *line, const uint8 *foreground)
{
   unsigned i;
   bool windowed = (DispControl & 0x08) != 0;
   uint8 window[2][LINE_SIZE]; /* For sprites inside and outside of it */

   if(windowed)
   {
      MakeWindow(window[0], SPRWindow, false);
      MakeWindow(window[1], SPRWindow, true);
   }

   for(i = LineSpriteCount[wsLine]; i-- > 0; )
   {
      const uint8 *sprite = SpriteTable[FrameWhichActive][LineSprites[wsLine][i]];
      uint32 attr         = sprite[1];
      int ys              = sprite[2];
      int xs              = sprite[3];
      uint32 palette      = 8 + ((attr >> 1) & 7);
      uint64 tile, mask, pixels;

      /* Beside the screen */
      if(xs >= 224 && xs < 249)
         continue;

      if(ys > 150)
         ys = (int8)ys;
      ys = wsLine - ys;

      if(xs >= 249)
         xs -= 256;

      xs  += LINE_START;
      tile = wsGetTile(sprite[0] | ((attr & 1) << 8), ys, attr & 0x80, attr & 0x40, 0);
      mask = SOLID(palette) ? ~(uint64)0 : OpaqueMask(tile);

      if(!(attr & 0x20)) /* behind the foreground */
      {
         memcpy(&pixels, foreground + xs, 8);
         mask &= ~pixels;
      }

      if(windowed)
      {
         memcpy(&pixels, window[(attr >> 4) & 1] + xs, 8);
         mask &= pixels;
      }

      memcpy(&pixels, line + xs, 8);
      pixels = (pixels & ~mask) | (TilePixels(tile, palette) & mask);
      memcpy(line + xs, &pixels, 8);
   }
}

static void wsScanline(uint16 *target, int step, int depth)
{
   uint8 line[LINE_SIZE];
   uint8 foreground[LINE_SIZE];
   const uint8 *in      = line + LINE_START;
   const uint32 *colors = wsVMode ? ColorMapC : ColorMapG;
   uint8 layers         = (LCDControl & 0x01) ? DispControl : 0; /* None if it is off */
   bool sprites         = (layers & 0x04) != 0;
   uint32 maps          = FGBGLoc & (wsVMode ? 0xFF : 0x77);
   unsigned x;

   if(sprites)
   {
      if(!LineSpritesValid)
         FindLineSprites();
      sprites = LineSpriteCount[wsLine] != 0;
   }

   memset(line, wsVMode ? BGColor : (wsColors[BGColor & 0x7] & 0xF), sizeof(line));
   if(sprites)
      memset(foreground, 0, sizeof(foreground));

   if(layers & 0x01)
      DrawLayer(line, maps & 0xF, BGXScroll, BGYScroll, NULL, NULL);

   /* Bit 5 enables the window, bit 4 draws outside of it */
   if(layers & 0x02)
   {
      uint8 window[LINE_SIZE];
      bool windowed = (DispControl & 0x20) != 0;

      if(windowed)
         MakeWindow(window, FGWindow, (DispControl & 0x10) != 0);

      DrawLayer(line, maps >> 4, FGXScroll, FGYScroll,
            windowed ? window : NULL, sprites ? foreground : NULL);
   }

   if(sprites)
      DrawSprites(line, foreground);

   if(depth == 24)
   {
      uint32 *target32 = (uint32*)target;

      for(x = 0; x < 224; x += 4, target32 += step * 4)
      {
         target32[0]        = colors[in[x]];
         target32[step]     = colors[in[x + 1]];
         target32[step * 2] = colors[in[x + 2]];
         target32[step * 3] = colors[in[x + 3]];
      }
   }
   else
   {
      for(x = 0; x < 224; x += 4, target += step * 4)
      {
         target[0]        = colors[in[x]];
         target[step]     = colors[in[x + 1]];
         target[step * 2] = colors[in[x + 2]];
         target[step * 3] = colors[in[x + 3]];
      }
   }
}

/* Draws up to and including the current line. A write to LCDVtotal during
 * vblank can make the line counter wrap past the first lines of a frame;
 * those are drawn along with the line it lands on, as are lines that were
 * skipped or need to be drawn again. */
static void DrawLines(MDFN_Surface *surface)
{
   uint8 line = wsLine;

   for(wsLine = NextLine; wsLine <= line; wsLine++)
   {
      int32 offset = wsLine * surface->pitch;

      if(surface->depth == 24)
         offset *= 2;

      wsScanline(surface->pixels + offset, surface->step, surface->depth);
   }

   NextLine = wsLine;
   wsLine   = line;
}

bool wsAtFrameStart(void)
{
   return NextLine == 0;
}

void wsRedrawFrame(void)
{
   NextLine = 0;
}

/* Counts down and returns whether it reached 0. control has bit 0 set to keep
 * the count, without which a timer at 1 fires every time, and bit 1 to start
 * over. */
static bool TimerStep(uint16 *counter, uint16 timer_period, uint8 timer_control)
{
   uint16 next = *counter - 1;

   if(!*counter)
      return false;

   if(timer_control & 0x01)
      *counter = (!next && (timer_control & 0x02)) ? timer_period : next;

   return !next;
}

/* Takes a copy of the sprite table for the next frame */
static void CopySprites(void)
{
   /* The table has 128 entries, after which it starts over */
   const uint8 *table = &wsRAM[(SPRBase & (wsVMode ? 0x3F : 0x1F)) << 9];
   unsigned first     = SpriteStart & 0x7F;
   unsigned count     = (SpriteCount > 0x80) ? 0x80 : SpriteCount;
   unsigned upper     = (count > 0x80 - first) ? 0x80 - first : count;

   FrameWhichActive   = !FrameWhichActive;
   LineSpritesValid   = false;

   SpriteCountCache[FrameWhichActive] = count;
   memcpy(SpriteTable[FrameWhichActive][0], table + (first << 2), upper << 2);
   memcpy(SpriteTable[FrameWhichActive][upper & 0x7F], table, (count - upper) << 2);
}

/* Interrupts come as the line counter changes, 32 cycles before the rest */
static void BeginLine(void)
{
   if(wsLine == LineCompare)
      WSwan_Interrupt(WSINT_LINE_HIT);

   if(TimerStep(&HBCounter, HBTimerPeriod, BTimerControl))
      WSwan_Interrupt(WSINT_HBLANK_TIMER);

   if(wsLine == 144)
   {
      CopySprites();
      WSwan_Interrupt(WSINT_VBLANK);
      if(TimerStep(&VBCounter, VBTimerPeriod, BTimerControl >> 2))
         WSwan_Interrupt(WSINT_VBLANK_TIMER);
      WSwan_PollKeys();
   }
}

/* Returns whether the picture is complete. The next line then begins with
 * the vblank interrupt, so that its handler gets the latest input. */
bool wsExecuteLine(MDFN_Surface *surface, bool skip)
{
   if(!LineBegun)
      BeginLine();
   LineBegun = false;

   Comm_Execute(32);
   WSwan_RTCClock(256);

   if(wsLine < 144 && !skip)
      DrawLines(surface);

   Comm_Process();
   WSwan_CheckSoundDMA();

   Comm_Execute(128);
   WSwan_CheckSoundDMA();


#define MAX(a,b) ((a >= b) ? a : b)


   Comm_Execute(96);
   wsLine = (wsLine + 1) % (MAX(144, LCDVtotal) + 1);

   if(wsLine != 144)
      return false;

   NextLine = 0;
   return true;
}

#define LERP_MONO_PALETTE_COLOR(start, end, offset) (uint32)(((float)(((15 - offset) * start) + (offset * end)) / 15.0f) + 0.5f)

void WSwan_SetMonoPalette(int depth, uint32 mono_start, uint32 mono_end)
{
   unsigned i;

   uint32 r_start = (mono_start >> 16) & 0xFF;
   uint32 g_start = (mono_start >>  8) & 0xFF;
   uint32 b_start = (mono_start      ) & 0xFF;

   uint32 r_end   = (mono_end   >> 16) & 0xFF;
   uint32 g_end   = (mono_end   >>  8) & 0xFF;
   uint32 b_end   = (mono_end        ) & 0xFF;

   for(i = 0; i < 16; i++)
   {
      uint32 neo_r = LERP_MONO_PALETTE_COLOR(r_start, r_end, i);
      uint32 neo_g = LERP_MONO_PALETTE_COLOR(g_start, g_end, i);
      uint32 neo_b = LERP_MONO_PALETTE_COLOR(b_start, b_end, i);

      switch(depth)
      {
         case 15: ColorMapG[i] = MAKECOLOR_15(neo_r, neo_g, neo_b, 0); break;
#if defined(ABGR1555)
         case 16: ColorMapG[i] = MAKECOLOR_15_1(neo_r, neo_g, neo_b, 0); break;
#else
         case 16: ColorMapG[i] = MAKECOLOR_16(neo_r, neo_g, neo_b, 0); break;
#endif
         case 24: ColorMapG[i] = MAKECOLOR_24(neo_r, neo_g, neo_b, 0); break;
      }
   }
}

void WSwan_SetPixelFormat(int depth, uint32 mono_start, uint32 mono_end)
{
   unsigned r, g, b;
   for(r = 0; r < 16; r++)
      for(g = 0; g < 16; g++)
         for(b = 0; b < 16; b++)
         {
            uint32 neo_r, neo_g, neo_b;

            neo_r = r * 17;
            neo_g = g * 17;
            neo_b = b * 17;

            switch(depth)
            {
               case 15: ColorMap[(r << 8) | (g << 4) | (b << 0)] = MAKECOLOR_15(neo_r, neo_g, neo_b, 0); break;
#if defined(ABGR1555)
               case 16: ColorMap[(r << 8) | (g << 4) | (b << 0)] = MAKECOLOR_15_1(neo_r, neo_g, neo_b, 0); break;
#else
               case 16: ColorMap[(r << 8) | (g << 4) | (b << 0)] = MAKECOLOR_16(neo_r, neo_g, neo_b, 0); break;
#endif
               case 24: ColorMap[(r << 8) | (g << 4) | (b << 0)] = MAKECOLOR_24(neo_r, neo_g, neo_b, 0); break;
            }
         }

   for(r = 0; r < 256; r++)
      ColorMapC[r] = ColorMap[wsCols[r]];

   WSwan_SetMonoPalette(depth, mono_start, mono_end);
}

void WSwan_GfxReset(void)
{
   unsigned u0;

   /* In vblank, so that every retro_run ends as one begins, also those of a
    * fixed length with the link port attached */
   wsLine=144;
   NextLine=0;
   LineBegun=true;
   wsSetVideo(0,true);

   memset(SpriteTable, 0, sizeof(SpriteTable));
   SpriteCountCache[0] = SpriteCountCache[1] = 0;
   FrameWhichActive = false;
   LineSpritesValid = false;
   DispControl = 0;
   BGColor = 0;
   LineCompare = 0xBB;
   SPRBase = 0;

   SpriteStart = 0;
   SpriteCount = 0;
   FGBGLoc = 0;

   FGWindow[0] = 0;
   FGWindow[1] = 0;
   FGWindow[2] = 0;
   FGWindow[3] = 0;
   SPRWindow[0] = 0;
   SPRWindow[1] = 0;
   SPRWindow[2] = 0;
   SPRWindow[3] = 0;

   BGXScroll = BGYScroll = 0;
   FGXScroll = FGYScroll = 0;
   LCDControl = 0;
   LCDIcons = 0;
   LCDVtotal = 158;
   LCDVsync = 155;

   VideoMode = 0;
   TestControl = 0;
   BTimerControl = 0;
   HBTimerPeriod = 0;
   VBTimerPeriod = 0;

   HBCounter = 0;
   VBCounter = 0;


   for(u0=0;u0<256;u0++)
   {
      wsCols[u0]    = 0;
      ColorMapC[u0] = ColorMap[0];
   }
}

int WSwan_GfxStateAction(StateMem *sm, int load, int data_only)
{
   SFORMAT StateRegs[] =
   {
      SFARRAY32N(&wsMonoPal[0][0], 16 * 4, "wsMonoPal"),
      SFARRAY32(wsColors, 8),

      SFVAR(wsLine),
      SFVAR(LineBegun),

      SFARRAYN(&SpriteTable[0][0][0], 2 * 0x80 * 4, "SpriteTable"),
      SFARRAY32N(&SpriteCountCache[0], 2 * 1, "SpriteCountCache"),
      SFVARN_BOOL(FrameWhichActive, "FrameWhichActive"),
      SFVAR(DispControl),
      SFVAR(BGColor),
      SFVAR(LineCompare),
      SFVAR(SPRBase),
      SFVAR(SpriteStart),
      SFVAR(SpriteCount),
      SFVAR(FGBGLoc),
      SFVARN(FGWindow[0], "FGx0"),
      SFVARN(FGWindow[1], "FGy0"),
      SFVARN(FGWindow[2], "FGx1"),
      SFVARN(FGWindow[3], "FGy1"),

      SFVARN(SPRWindow[0], "SPRx0"),
      SFVARN(SPRWindow[1], "SPRy0"),

      SFVARN(SPRWindow[2], "SPRx1"),
      SFVARN(SPRWindow[3], "SPRy1"),

      SFVAR(BGXScroll),
      SFVAR(BGYScroll),
      SFVAR(FGXScroll),
      SFVAR(FGYScroll),
      SFVAR(LCDControl),
      SFVAR(LCDIcons),
      SFVAR(LCDVtotal),

      SFVAR(BTimerControl),
      SFVAR(TestControl),
      SFVAR(LCDVsync),
      SFVAR(HBTimerPeriod),
      SFVAR(VBTimerPeriod),

      SFVAR(HBCounter),
      SFVAR(VBCounter),

      SFVAR(VideoMode),
      SFEND
   };

   if(load)
   {
      LineSpritesValid = false;
      LineBegun = true; /* As in older states */
   }

   if(!MDFNSS_StateAction(sm, load, data_only, StateRegs, "GFX", false))
      return(0);

   if(load)
   {
      unsigned i, j;
      for(i = 0; i < 2; i++)
      {
         if(SpriteCountCache[i] > 0x80)
            SpriteCountCache[i] = 0x80;
      }

      for(i = 0; i < 16; i++)
         for(j = 0; j < 4; j++)
            wsMonoPal[i][j] &= 0x7;

      wsSetVideo(VideoMode, true);
      wsRedrawFrame();
   }

   return(1);
}
