#include <sys/types.h>

#include <libretro.h>
#include <retro_math.h>

#include "libretro_core_options.h"

#include "mednafen/settings.h"
#include "mednafen/git.h"
#include "mednafen/wswan/wswan.h"
#include "mednafen/wswan/gfx.h"
#include "mednafen/wswan/interrupt.h"
#include "mednafen/wswan/wswan-memory.h"
#include "mednafen/wswan/start.inc"
#include "mednafen/wswan/sound.h"
#include "mednafen/wswan/v30mz.h"
#include "mednafen/wswan/rtc.h"
#include "mednafen/wswan/comm.h"
#include "mednafen/state_inline.h"
#include "mednafen/wswan/eeprom.h"

#if defined(_3DS)
void* linearMemAlign(size_t size, size_t alignment);
void linearFree(void* mem);
#endif

#define MEDNAFEN_CORE_NAME "Beetle WonderSwan"
#define MEDNAFEN_CORE_VERSION "v0.9.35.1"
#define MEDNAFEN_CORE_EXTENSIONS "ws|wsc|pc2"
#define MEDNAFEN_CORE_TIMING_FPS (3072000.0 / (159.0 * 256.0))
#define MEDNAFEN_CORE_GEOMETRY_BASE_W 224
#define MEDNAFEN_CORE_GEOMETRY_BASE_H 144
#define MEDNAFEN_CORE_GEOMETRY_MAX_W 224
#define MEDNAFEN_CORE_GEOMETRY_MAX_H 144
#define MEDNAFEN_CORE_GEOMETRY_ASPECT_RATIO (14.0 / 9.0)
#define FB_WIDTH 224
#define FB_HEIGHT 144

/* core options */
static int RETRO_SAMPLE_RATE = 44100;

static int RETRO_PIX_BYTES = 2;
static int RETRO_PIX_DEPTH = 15;

static retro_log_printf_t log_cb;
static retro_video_refresh_t video_cb;
static retro_audio_sample_batch_t audio_batch_cb;
static retro_environment_t environ_cb;
static retro_input_poll_t input_poll_cb;
static retro_input_state_t input_state_cb;

static bool libretro_supports_bitmasks = false;

typedef enum
{
   DISPLAY_ROTATION_MANUAL = 0,
   DISPLAY_ROTATION_PORTRAIT,
   DISPLAY_ROTATION_LANDSCAPE
} retro_display_rotation_t;

static retro_display_rotation_t retro_display_rotation = DISPLAY_ROTATION_MANUAL;

static bool rotate_tall               = false;
static bool select_pressed_last_frame = false;
static bool hw_rotate_enabled         = false;

static unsigned rotate_joymap = 0;

/* Frame storage for when the frontend does not lend a framebuffer */
static uint16_t *frame_buf = NULL;
/* While the link port is attached, a retro_run can end within a frame, so
 * there are two of them: one can be shown while the next is begun. This is
 * the one frames are drawn to. */
static unsigned frame_buf_index = 0;

#define RETRO_60HZ_FPS         ((4.0 * MEDNAFEN_CORE_TIMING_FPS) / 5.0)
#define RETRO_60HZ_CYCLE_INDEX 4

/* int16_t entries of queued audio stored in a savestate */
#define AUDIO_STATE_SAMPLES 8192
/* Large enough for a full savestate backlog followed by the five
 * emulated frames of a 60Hz cycle at the highest output rate, with every
 * frame at the longest line count LCDVtotal allows */
#define AUDIO_BUF_SAMPLES   24576

/* The sound core writes each frame here and the frontend reads it from
 * here. In 60Hz mode, samples stay queued across retro_run() calls until
 * the pulldown cycle ends. */
static int16_t audio_buf[AUDIO_BUF_SAMPLES];
static int32_t audio_buf_read          = 0; /* First queued entry */
static int32_t audio_buf_write         = 0; /* End of the queued entries */
static int32_t audio_samples_per_frame = 0; /* Frames output per retro_run() at 60Hz */

static bool retro_60hz_enabled             = false;
static uint16_t retro_60hz_counter         = 0;

/* Forward declarations for lrav_reset() */
static int64_t audio_low_pass_acc_left;
static int64_t audio_low_pass_acc_right;

/* Reset the presentation-side A/V state: the low-pass filter's
 * IIR accumulators and the 60Hz pulldown cadence/cache. Called at
 * game load and console reset so a statically linked core cannot
 * carry this state across sessions, and so reset -> N frames is
 * reproducible. */
static void lrav_reset(void)
{
   audio_low_pass_acc_left          = 0;
   audio_low_pass_acc_right         = 0;
   retro_60hz_counter               = 0;
   audio_buf_read                   = 0;
   audio_buf_write                  = 0;
}

static void retro_60hz_init(void)
{
   retro_60hz_counter = 0;
   audio_buf_read     = 0;
   audio_buf_write    = 0;

   /* Get expected number of samples per 60Hz
    * frame
    * > Round down - any excess samples will be read
    *   out at the end of each 4/5 frame cycle */
   /* rate / (4/5 * 3072000/(159*256)), floored, in exact
    * integer arithmetic (feeds the audio cadence, so it must
    * be identical on every platform) */
   audio_samples_per_frame = (int32_t)
         (((int64_t)RETRO_SAMPLE_RATE * 159 * 256 * 5) / (3072000LL * 4));
}

static bool audio_low_pass_enabled      = false;

static void audio_low_pass_apply(int16_t *samples, int32_t frames)
{
   while (frames-- > 0)
   {
      int64_t drop_current_left;
      int64_t drop_current_right;

      /* Left channel */
      drop_current_left        = ((int64_t)*samples * 65536 - audio_low_pass_acc_left) >> 3;
      audio_low_pass_acc_left += drop_current_left;
      *samples++               = (int16_t)((audio_low_pass_acc_left >> 16) & 0xFFFF);

      /* Right channel */
      drop_current_right        = ((int64_t)*samples * 65536 - audio_low_pass_acc_right) >> 3;
      audio_low_pass_acc_right += drop_current_right;
      *samples++                = (int16_t)((audio_low_pass_acc_right >> 16) & 0xFFFF);
   }
}

/* Mono palettes */

struct ws_mono_palette
{
   const char *name;
   uint32 start;
   uint32 end;
};

static struct ws_mono_palette ws_mono_palettes[] = {
   { "default",                0x000000, 0xFFFFFF },
   { "wonderswan",             0x3E3D20, 0x9B9D66 },
   { "wondeswan_color",        0x1B201E, 0xD7D49D },
   { "swancrystal",            0x151108, 0xFFFCCA },
   { "gb_dmg",                 0x00420C, 0x578200 },
   { "gb_pocket",              0x2A3325, 0xA7B19A },
   { "gb_light",               0x00778D, 0x01CBDF },
   { "blossom_pink",           0x180F0F, 0xF09898 },
   { "bubbles_blue",           0x0D1418, 0x88D0F0 },
   { "buttercup_green",        0x12160D, 0xB8E088 },
   { "digivice",               0x000000, 0x8C8C73 },
   { "game_com",               0x000000, 0xA7BF6B },
   { "gameking",               0x184221, 0x8CCE94 },
   { "game_master",            0x2D2D2B, 0x829FA6 },
   { "golden_wild",            0x120F0A, 0xB99F65 },
   { "greenscale",             0x0C360C, 0x9CBE0C },
   { "hokage_orange",          0x170D08, 0xEA8352 },
   { "labo_fawn",              0x15110B, 0xD7AA73 },
   { "legendary_super_saiyan", 0x101509, 0xA5DB5A },
   { "microvision",            0x303030, 0xA0A0A0 },
   { "million_live_gold",      0x141109, 0xCDB261 },
   { "odyssey_gold",           0x131000, 0xC2A000 },
   { "shiny_sky_blue",         0x0E1216, 0x8CB6DF },
   { "slime_blue",             0x040E14, 0x2F8CCC },
   { "ti_83",                  0x181810, 0x9CA684 },
   { "travel_wood",            0x482810, 0xF8D8B0 },
   { "virtual_boy",            0x000000, 0xE30000 },
   { NULL, 0, 0 },
};

static uint32 mono_pal_start = 0x000000;
static uint32 mono_pal_end   = 0xFFFFFF;

static bool find_mono_palette(const char* name,
      uint32 *start, uint32 *end)
{
   bool palette_found = false;
   unsigned i;

   for (i = 0; ws_mono_palettes[i].name; i++)
   {
      if (!strcmp(ws_mono_palettes[i].name, name))
      {
         *start        = ws_mono_palettes[i].start;
         *end          = ws_mono_palettes[i].end;
         palette_found = true;
         break;
      }
   }

   if (!palette_found)
   {
      *start = 0x000000;
      *end   = 0xFFFFFF;
   }

   return palette_found;
}

/* Frameskipping */

static unsigned frameskip_type             = 0;
static unsigned frameskip_threshold        = 0;
static uint16_t frameskip_counter          = 0;

static bool retro_audio_buff_active        = false;
static unsigned retro_audio_buff_occupancy = 0;
static bool retro_audio_buff_underrun      = false;
/* Maximum number of consecutive frames that
 * can be skipped */
#define FRAMESKIP_MAX 30

static unsigned audio_latency              = 0;
static bool update_audio_latency           = false;

static void retro_audio_buff_status_cb(
      bool active, unsigned occupancy, bool underrun_likely)
{
   retro_audio_buff_active    = active;
   retro_audio_buff_occupancy = occupancy;
   retro_audio_buff_underrun  = underrun_likely;
}

static void init_frameskip(void)
{
   if (frameskip_type > 0)
   {
      struct retro_audio_buffer_status_callback buf_status_cb;

      buf_status_cb.callback = retro_audio_buff_status_cb;
      if (!environ_cb(RETRO_ENVIRONMENT_SET_AUDIO_BUFFER_STATUS_CALLBACK,
            &buf_status_cb))
      {
         if (log_cb)
            log_cb(RETRO_LOG_WARN, "Frameskip disabled - frontend does not support audio buffer status monitoring.\n");

         retro_audio_buff_active    = false;
         retro_audio_buff_occupancy = 0;
         retro_audio_buff_underrun  = false;
         audio_latency              = 0;
      }
      else
      {
         float fps;
         float latency_factor;
         float frame_time_msec;

         if (retro_60hz_enabled)
         {
            fps            = (float)RETRO_60HZ_FPS;
            latency_factor = 6.0f;
         }
         else
         {
            fps            = (float)MEDNAFEN_CORE_TIMING_FPS;
            latency_factor = 8.0f;
         }

         /* Frameskip is enabled - increase frontend
          * audio latency to minimise potential
          * buffer underruns */
         frame_time_msec = 1000.0f / fps;

         /* Set latency to an integer multiple of
          * the current frame time...
          * > At 60Hz we normally use a 6x multiplier
          * > The native (unusually high) 75Hz of the
          *   WonderSwan seems to place greater demands
          *   on the frontend, so we increase the
          *   multiplier to 8x; this gives the frontend
          *   more room to manoeuvre, and improves the
          *   efficacy of the 'Auto' frameskip setting */
         audio_latency = (unsigned)((latency_factor * frame_time_msec) + 0.5f);

         /* ...then round up to nearest multiple of 32 */
         audio_latency = (audio_latency + 0x1F) & ~0x1F;
      }
   }
   else
   {
      environ_cb(RETRO_ENVIRONMENT_SET_AUDIO_BUFFER_STATUS_CALLBACK, NULL);
      audio_latency = 0;
   }

   update_audio_latency = true;
}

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

int 		wsc = 1;			/*color/mono*/
uint32		rom_size;

uint16 WSButtonStatus;

static void Reset(void)
{
   int u0;

   v30mz_reset();				/* Reset CPU */
   WSwan_MemoryReset();
   Comm_Reset();
   WSwan_GfxReset();
   WSwan_SoundReset();
   WSwan_InterruptReset();
   WSwan_RTCReset();
   WSwan_EEPROMReset();

   for(u0=0;u0<0xc8;u0++)
   {
      /* A write to 0x69 is a sample for Hyper Voice */
      if(u0 != 0xC4 && u0 != 0xC5 && u0 != 0xBA && u0 != 0xBB && u0 != 0x69)
         WSwan_writeport(u0,startio[u0]);
   }

   /* The value above is not the last bank of these */
   if(rom_size > 0x1000000)
      WSwan_writeport(0xC0, 0x3F);

   v30mz_set_reg(NEC_SS,0);
   v30mz_set_reg(NEC_SP,0x2000);
}

static uint32 SRAMSize;

/* Set from loading a game until its SRAM is first used, if it is the
 * cartridge that sram_seed_apply() is for */
static bool sram_seed_pending = false;

/* The cartridge has a Bandai 2003 mapper, which comes with a clock */
static bool has_rtc = false;
/* Set from loading a game until the clock's save is in */
static bool rtc_load_pending = false;

/* ROM image made by the loader; NULL while the frontend's is borrowed */
static uint8 *rom_buf = NULL;

typedef struct
{
   uint32 addr;
   uint8 val;
} ram_cheat_t;

static ram_cheat_t *cheats = NULL;
static uint32 cheat_count  = 0;
static uint32 cheat_alloc  = 0;

/* The frontend owns the cheat list and only ever adds to it or clears it.
 * Addresses cover internal RAM at 0x0000-0xFFFF and cartridge SRAM
 * linearly from 0x10000, and are checked by retro_cheat_set(). */
static bool cheat_add(uint32 addr, uint8 val)
{
   if (cheat_count == cheat_alloc)
   {
      uint32 new_alloc     = cheat_alloc ? (cheat_alloc << 1) : 8;
      ram_cheat_t *new_buf = (ram_cheat_t*)realloc(cheats,
            new_alloc * sizeof(*cheats));

      if (!new_buf)
         return false;

      cheats      = new_buf;
      cheat_alloc = new_alloc;
   }

   cheats[cheat_count].addr = addr;
   cheats[cheat_count].val  = val;
   cheat_count++;
   return true;
}

static void cheats_apply(void)
{
   uint32 i;

   for (i = 0; i < cheat_count; i++)
   {
      uint32 addr = cheats[i].addr;

      if (addr >= 0x10000)
         wsSRAM[addr - 0x10000] = cheats[i].val;
      else if (wsRAM[addr] != cheats[i].val)
         WSwan_writemem20(addr, cheats[i].val); /* Keeps the decoded tiles and palettes current */
   }
}

/* One cartridge follows two pointers kept in SRAM at the start of a link
 * battle, but only writes them during a battle. On a save that has seen none
 * they are zero, and the battle hangs. This gives it the values it stores
 * there itself, as found by RetroXR's fork of this core.
 *
 * It has to wait for the frontend to copy the save file in, which happens
 * after retro_load_game(). A loaded state is left as it is. */
static void sram_seed_apply(void)
{
   sram_seed_pending = false;

   if (wsSRAM[0x3C] | wsSRAM[0x3D] | wsSRAM[0x3E] | wsSRAM[0x3F])
      return;

   wsSRAM[0x3C] = 0xB0; /* 09B0 */
   wsSRAM[0x3D] = 0x09;
   wsSRAM[0x3E] = 0xC0; /* 0AC0 */
   wsSRAM[0x3F] = 0x0A;
}

/* To be called before the saves are first used: frontends put them in place
 * after loading the game */
static void saves_apply(void)
{
   if (sram_seed_pending)
      sram_seed_apply();

   if (rtc_load_pending)
      WSwan_RTCLoadSave();
   rtc_load_pending = false;
}

static uint8 *chee = NULL;

static void frame_buf_free(void)
{
   if (frame_buf)
#if defined(_3DS)
      linearFree(frame_buf);
#else
      free(frame_buf);
#endif
   frame_buf = NULL;
}

/* Points the surface at the memory the next frame is drawn to, which is
 * the frontend's own framebuffer if it lends one. Without rotation support
 * in the frontend, portrait frames are drawn rotated. Returns the memory
 * and the pitch in bytes to hand to video_cb. */
static void *frame_acquire(MDFN_Surface *surface, bool borrow, size_t *pitch)
{
   bool rotated    = rotate_tall && !hw_rotate_enabled;
   unsigned width  = rotated ? FB_HEIGHT : FB_WIDTH;
   unsigned height = rotated ? FB_WIDTH  : FB_HEIGHT;
   void *data      = frame_buf + frame_buf_index * (FB_WIDTH * FB_HEIGHT * 2);
   int32_t row;

   *pitch          = width * RETRO_PIX_BYTES;

   if (borrow)
   {
      struct retro_framebuffer fb;
      enum retro_pixel_format format = (RETRO_PIX_DEPTH == 24)
            ? RETRO_PIXEL_FORMAT_XRGB8888
            : (RETRO_PIX_DEPTH == 16)
            ? RETRO_PIXEL_FORMAT_RGB565
            : RETRO_PIXEL_FORMAT_0RGB1555;

      fb.data         = NULL;
      fb.width        = width;
      fb.height       = height;
      fb.pitch        = 0;
      fb.format       = format;
      fb.access_flags = RETRO_MEMORY_ACCESS_WRITE;
      fb.memory_flags = 0;

      /* Rotated drawing jumps a row per pixel, which is only worth it
       * in cached memory */
      if (environ_cb(RETRO_ENVIRONMENT_GET_CURRENT_SOFTWARE_FRAMEBUFFER, &fb) &&
          fb.data && fb.format == format &&
          (fb.pitch % RETRO_PIX_BYTES) == 0 &&
          (!rotated || (fb.memory_flags & RETRO_MEMORY_TYPE_CACHED)))
      {
         data   = fb.data;
         *pitch = fb.pitch;
      }
   }

   row             = (int32_t)(*pitch / RETRO_PIX_BYTES);
   surface->depth  = RETRO_PIX_DEPTH;

   if (rotated)
   {
      /* 90 degrees counter-clockwise: columns run up the rows */
      surface->pixels = (uint16_t*)((uint8_t*)data +
            (FB_WIDTH - 1) * *pitch);
      surface->pitch  = 1;
      surface->step   = -row;
   }
   else
   {
      surface->pixels = (uint16_t*)data;
      surface->pitch  = row;
      surface->step   = 1;
   }

   return data;
}

/* Moves what was drawn of an unfinished frame out of the frontend's
 * framebuffer, which does not survive this retro_run. */
static void frame_keep(const void *frame, size_t pitch)
{
   MDFN_Surface surface;
   size_t row;
   unsigned y;
   unsigned height = (rotate_tall && !hw_rotate_enabled) ? FB_WIDTH : FB_HEIGHT;
   uint8_t *own    = (uint8_t*)frame_acquire(&surface, false, &row);

   if (own != frame)
      for (y = 0; y < height; y++)
         memcpy(own + y * row, (const uint8_t*)frame + y * pitch, row);
}

/* Runs the fixed span of a retro_run while the link port is attached. It
 * usually is one frame, but LCDVtotal can make the two drift apart. Returns
 * the last frame finished within it and its pitch, or NULL if there is none. */
static void *run_link_span(MDFN_Surface *surface, bool skip,
      void *frame, size_t *pitch)
{
   unsigned line;
   void *shown        = NULL;
   size_t shown_pitch = *pitch;

   Comm_LinkFrameStart();

   for (line = 0; line < COMM_SPAN_LINES; line++)
   {
      if (!wsExecuteLine(surface, skip))
         continue;

      shown       = frame;
      shown_pitch = *pitch;

      /* Leave it alone from here on */
      frame_buf_index ^= 1;
      frame            = frame_acquire(surface, false, pitch);
   }

   Comm_LinkFrameEnd();

   if (!shown && !skip)
      frame_keep(frame, *pitch);

   *pitch = shown_pitch;
   return shown;
}

/* Returns the picture to show, NULL to repeat the last one. */
static void *Emulate(EmulateSpecStruct *espec,
      int skip_frame, int update_sample_rate, void *frame, size_t *pitch)
{
   espec->skip             = skip_frame;
   espec->SoundBufSize     = 0;

   if (update_sample_rate)
      WSwan_SetSoundRate(RETRO_SAMPLE_RATE);

   WSButtonStatus          = chee[0] | (chee[1] << 8);

   cheats_apply();

   if (Comm_LinkAttached())
      frame = run_link_span(espec->surface, espec->skip != 0, frame, pitch);
   else
      while (!wsExecuteLine(espec->surface, espec->skip));

   /* Anything that does not fit stays in the resampler */
   espec->SoundBufSize = WSwan_SoundFlush(audio_buf + audio_buf_write,
         (AUDIO_BUF_SAMPLES - audio_buf_write) >> 1);

   if (audio_low_pass_enabled)
      audio_low_pass_apply(audio_buf + audio_buf_write,
            espec->SoundBufSize);

   audio_buf_write += espec->SoundBufSize << 1;

   v30mz_rewind();

   return skip_frame ? NULL : frame;
}

static bool wswan_is_ww = false;

/* Standard CRC-32 (IEEE 802.3), as used by upstream for the
 * WonderWitch firmware fingerprint. */
static uint32 lr_crc32(uint32 crc, const uint8 *data, size_t len)
{
   static uint32 tab[256];
   static bool tab_init = false;
   size_t i;

   if(!tab_init)
   {
      uint32 c;
      unsigned n, k;

      for(n = 0; n < 256; n++)
      {
         c = (uint32)n;
         for(k = 0; k < 8; k++)
            c = (c & 1) ? (0xEDB88320UL ^ (c >> 1)) : (c >> 1);
         tab[n] = c;
      }
      tab_init = true;
   }

   crc = ~crc;
   for(i = 0; i < len; i++)
      crc = tab[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
   return ~crc;
}

static void CloseGame(void)
{
   WSwan_MemoryKill();

   if(rom_buf)
      free(rom_buf);
   rom_buf     = NULL;

   if(cheats)
      free(cheats);
   cheats      = NULL;
   cheat_count = 0;
   cheat_alloc = 0;
}

/* With persistent set, data stays valid until the game is unloaded. */
static bool Load(const uint8_t *data, size_t size, bool persistent)
{
   uint32 real_rom_size;
   uint8 header[10];
   unsigned i;
   bool patch_entry;

   if(size < 65536)
      return false;

   real_rom_size = (size + 0xFFFF) & ~0xFFFF;
   rom_size      = next_pow2(real_rom_size);

   for(i = 0; i < 10; i++)
   {
      size_t offset = real_rom_size - 10 + i;
      header[i]     = (offset < size) ? data[offset] : 0;
   }

   /* Detective Conan: WS cpu is using cache/pipeline or
    * there's protected ROM bank where pointing CS */
   patch_entry = (header[8] | (header[9] << 8)) == 0x8de1
         && header[0] == 0x01 && header[2] == 0x27;

   /* The image can be used where it is if it needs no padding and no
    * changes. WonderWitch images are copied by WSwan_MemoryInit(). */
   if(rom_size == size && !patch_entry && (persistent || rom_size == 524288))
      wsCartROM = data;
   else
   {
      uint32 pad = rom_size - real_rom_size;

      rom_buf    = (uint8 *)malloc(rom_size);
      if(!rom_buf)
         return false;

      /* This real_rom_size vs rom_size funny business 
       * is intended primarily for handling
       * WSR files. */
      memset(rom_buf, 0xFF, pad);
      memcpy(rom_buf + pad, data, size);
      memset(rom_buf + pad + size, 0, real_rom_size - size);
      wsCartROM = rom_buf;
   }

   /* WonderWitch firmware detection, as upstream: 512KB image,
    * "ELISA" font signature, known footer checksum, minus a
    * blocklist of retail images that happen to match. */
   wswan_is_ww = false;
   if(rom_size == 524288 &&
      !memcmp(&wsCartROM[0x70000], "ELISA", 5) &&
      lr_crc32(0, &wsCartROM[0x7FFF0], 0x10) == 0x0d05ed64)
   {
      static const uint32 ww_blocklist[3] =
      {
         0x63f00316, 0x60fd569b, 0xe11538f8
      };
      uint32 crc32_sans_l64k = lr_crc32(0, wsCartROM, 0x70000);
      bool blisted = false;

      for(i = 0; i < 3; i++)
      {
         if(crc32_sans_l64k == ww_blocklist[i])
         {
            blisted = true;
            break;
         }
      }

      wswan_is_ww = !blisted;
   }

   has_rtc          = header[7] == 0x01 || wswan_is_ww;
   rtc_load_pending = has_rtc;

   SRAMSize = 0;
   eeprom_size = 0;

   switch(header[5])
   {
      case 0x01: SRAMSize =   8 * 1024; break;
      case 0x02: SRAMSize =  32 * 1024; break;
      case 0x03: SRAMSize = 128 * 1024; break;
      case 0x04: SRAMSize = 256 * 1024; break; /* Dicing Knight!, Judgement Silver */
      case 0x05: SRAMSize = 512 * 1024; break; /* Wonder Gate */

      case 0x10: eeprom_size = 128; break;
      case 0x20: eeprom_size = 2 *1024; break;
      case 0x50: eeprom_size = 1024; break;
   }

   sram_seed_pending = SRAMSize && !wswan_is_ww
         && header[0] == 0x01 && header[2] == 0x29
         && (header[8] | (header[9] << 8)) == 0xfd2e;

   if(patch_entry && rom_size > 0xfffec)
   {
      rom_buf[0xfffe8]=0xea;
      rom_buf[0xfffe9]=0x00;
      rom_buf[0xfffea]=0x00;
      rom_buf[0xfffeb]=0x00;
      rom_buf[0xfffec]=0x20;
   }

   /* A 512KB image that turned out not to be WonderWitch */
   if(!wswan_is_ww && !persistent && !rom_buf)
   {
      rom_buf = (uint8 *)malloc(rom_size);
      if(!rom_buf)
         return false;
      memcpy(rom_buf, data, rom_size);
      wsCartROM = rom_buf;
   }

   v30mz_init(WSwan_readmem20, WSwan_writemem20, WSwan_readport, WSwan_writeport);
   if(!WSwan_MemoryInit(SRAMSize, has_rtc, wswan_is_ww)) /* EEPROM and SRAM are set up in this func. */
      return false;

   WSwan_SoundInit();

   WSwan_RTCInit();

   lrav_reset();

   wsMakeTiles();

   Reset();

   return true;
}

int StateAction(StateMem *sm, int load, int data_only)
{
   if(!v30mz_StateAction(sm, load, data_only))
      return 0;
   /* Call MemoryStateAction before others StateActions... */
   if(!WSwan_MemoryStateAction(sm, load, data_only))
      return 0;
   if(!Comm_StateAction(sm, load, data_only))
      return 0;
   if(!WSwan_GfxStateAction(sm, load, data_only))
      return 0;
   if(!WSwan_RTCStateAction(sm, load, data_only))
      return 0;
   if(!WSwan_InterruptStateAction(sm, load, data_only))
      return 0;
   if(!WSwan_SoundStateAction(sm, load, data_only))
      return 0;
   if(!WSwan_EEPROMStateAction(sm, load, data_only))
      return 0;

   /* States from before send-ready was a level do not have it asserted */
   if(load)
      Comm_UpdateInterrupts();

   /* Presentation-chain state that affects reproducibility:
    * the audio low-pass filter's IIR accumulators, and the 60Hz
    * pulldown cadence plus its cached-audio backlog. The 60Hz
    * counter schedules an extra emulated frame every fifth
    * retro_run, so leaving it out desyncs runahead and netplay
    * resimulation whenever 60Hz mode is enabled; the accumulators
    * and cache keep audio sample-exact across a state load.
    * Section is optional: states from older cores simply reset
    * this block. */
   {
      /* The queued audio is saved from and loaded into the output
       * buffer itself. A load always starts it at the beginning. */
      int16_t *lrav_60hz_cache = audio_buf + (load ? 0 : audio_buf_read);
      int32_t lrav_60hz_pos    = 0;

      SFORMAT LRAVRegs[] =
      {
         SFVARN(audio_low_pass_acc_left, "LPAccL"),
         SFVARN(audio_low_pass_acc_right, "LPAccR"),
         SFVARN(retro_60hz_counter, "60HzCounter"),
         SFVARN(lrav_60hz_pos, "60HzCachePos"),
         SFARRAY16N(lrav_60hz_cache, AUDIO_STATE_SAMPLES, "60HzCache"),
         { 0, 0, 0, 0 }
      };

      if(!load)
      {
         lrav_60hz_pos = audio_buf_write - audio_buf_read;
         if(lrav_60hz_pos > AUDIO_STATE_SAMPLES)
            lrav_60hz_pos = AUDIO_STATE_SAMPLES;
         /* The section has a fixed size: clear what lies past the
          * queue so the state depends only on the emulation state.
          * audio_buf_read never exceeds three 60Hz frames, which
          * keeps the window inside the buffer. */
         memset(lrav_60hz_cache + lrav_60hz_pos, 0,
               (AUDIO_STATE_SAMPLES - lrav_60hz_pos) * sizeof(int16_t));
      }
      else
      {
         /* Defaults if the section is absent from the state */
         audio_low_pass_acc_left  = 0;
         audio_low_pass_acc_right = 0;
         retro_60hz_counter       = 0;
      }

      if(!MDFNSS_StateAction(sm, load, data_only, LRAVRegs, "LRAV", true))
         return 0;

      if(load)
      {
         if(lrav_60hz_pos < 0 || lrav_60hz_pos > AUDIO_STATE_SAMPLES)
            lrav_60hz_pos = 0;
         lrav_60hz_pos &= ~1;
         retro_60hz_counter %= (RETRO_60HZ_CYCLE_INDEX + 1);

         /* Outside 60Hz mode there is no cycle to resume */
         if(!retro_60hz_enabled)
         {
            retro_60hz_counter = 0;
            lrav_60hz_pos      = 0;
         }

         audio_buf_read  = 0;
         audio_buf_write = lrav_60hz_pos;
      }
   }

   return 1;
}

static void DoSimpleCommand(int cmd)
{
   switch(cmd)
   {
      case MDFN_MSC_POWER:
      case MDFN_MSC_RESET:
         lrav_reset();
         Reset();
         break;
   }
}

static bool update_audio = false;
static bool update_video = false;

static void check_system_specs(void)
{
   /* TODO - should theoretically be level 4, but apparently
    * doesn't run at fullspeed on PSP (yet) */
   unsigned level = 4;
   environ_cb(RETRO_ENVIRONMENT_SET_PERFORMANCE_LEVEL, &level);
}

static void check_depth(void)
{
   if (RETRO_PIX_DEPTH == 24)
   {
      enum retro_pixel_format rgb888 = RETRO_PIXEL_FORMAT_XRGB8888;

      if (!environ_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &rgb888))
      {
         if (log_cb) log_cb(RETRO_LOG_ERROR, "Pixel format XRGB8888 not supported by platform.\n");

         RETRO_PIX_BYTES = 2;
         RETRO_PIX_DEPTH = 15;
      }
   }

#if defined(FRONTEND_SUPPORTS_RGB565)
   if (RETRO_PIX_BYTES == 2)
   {
      enum retro_pixel_format rgb565 = RETRO_PIXEL_FORMAT_RGB565;

      if (environ_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &rgb565))
      {
         if (log_cb) log_cb(RETRO_LOG_INFO, "Frontend supports RGB565 - will use that instead of XRGB1555.\n");

         RETRO_PIX_DEPTH = 16;
      }
   }
#endif
}

static void rotate_display(void)
{
   /* A frame in progress has been drawn the other way round */
   wsRedrawFrame();

   if (hw_rotate_enabled)
   {
      struct retro_game_geometry new_geom = {
            FB_WIDTH,
            FB_HEIGHT,
            FB_WIDTH,
            FB_HEIGHT,
            rotate_tall ? (9.0 / 14.0) : (14.0 / 9.0)
      };
      unsigned rot_angle = rotate_tall ?
            1 : /* 90 degrees */
            0;  /* 0 degrees  */

      environ_cb(RETRO_ENVIRONMENT_SET_GEOMETRY, (void*)&new_geom);
      environ_cb(RETRO_ENVIRONMENT_SET_ROTATION, (void*)&rot_angle);
   }
   else
   {
      struct retro_game_geometry new_geom = {
            rotate_tall ? FB_HEIGHT : FB_WIDTH,
            rotate_tall ? FB_WIDTH  : FB_HEIGHT,
            FB_WIDTH,
            FB_WIDTH,
            rotate_tall ? (9.0 / 14.0) : (14.0 / 9.0)
      };

      environ_cb(RETRO_ENVIRONMENT_SET_GEOMETRY, (void*)&new_geom);
   }
}

static void check_variables(int startup)
{
   struct retro_variable var = {0};
   uint32 prev_mono_pal_start;
   uint32 prev_mono_pal_end;
   unsigned prev_frameskip_type;
   bool update_60hz_mode = false;

   /* Owner profile options are consumed once, at content load,
    * when WSwan_EEPROMInit() writes the internal EEPROM. */
   if (startup)
   {
      char frontend_name[17];

      var.key   = "wswan_language";
      var.value = NULL;
      setting_wswan_language = 1;
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
         if (!strcmp(var.value, "japanese"))
            setting_wswan_language = 0;

      var.key   = "wswan_birth_year";
      var.value = NULL;
      setting_wswan_byear = 1989;
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
      {
         uint32 v = (uint32)atoi(var.value);
         if (v >= 1920 && v <= 2029)
            setting_wswan_byear = v;
      }

      var.key   = "wswan_birth_month";
      var.value = NULL;
      setting_wswan_bmonth = 6;
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
      {
         uint32 v = (uint32)atoi(var.value);
         if (v >= 1 && v <= 12)
            setting_wswan_bmonth = v;
      }

      var.key   = "wswan_birth_day";
      var.value = NULL;
      setting_wswan_bday = 23;
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
      {
         uint32 v = (uint32)atoi(var.value);
         if (v >= 1 && v <= 31)
            setting_wswan_bday = v;
      }

      var.key   = "wswan_sex";
      var.value = NULL;
      setting_wswan_sex = 2;
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
         if (!strcmp(var.value, "male"))
            setting_wswan_sex = 1;

      var.key   = "wswan_blood";
      var.value = NULL;
      setting_wswan_blood = 3;
      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
      {
         if (!strcmp(var.value, "a"))
            setting_wswan_blood = 1;
         else if (!strcmp(var.value, "b"))
            setting_wswan_blood = 2;
         else if (!strcmp(var.value, "ab"))
            setting_wswan_blood = 4;
      }

      strcpy(setting_wswan_name, "Mednafen");
      var.key   = "wswan_name_source";
      var.value = NULL;
      if (!(environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value &&
            !strcmp(var.value, "default")))
      {
         const char *username = NULL;
         if (environ_cb(RETRO_ENVIRONMENT_GET_USERNAME, &username) &&
             username && username[0])
         {
            size_t i;
            /* Internal EEPROM name is 16 chars; EEPROMInit maps
             * the charset (A-Z, a-z, 0-9, space) itself. */
            for (i = 0; i < 16 && username[i]; i++)
               frontend_name[i] = username[i];
            frontend_name[i] = '\0';
            strcpy(setting_wswan_name, frontend_name);
         }
      }
   }

   var.key = "wswan_rotate_display",
   var.value = NULL;

   retro_display_rotation = DISPLAY_ROTATION_MANUAL;

   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      if (!strcmp(var.value, "portrait"))
         retro_display_rotation = DISPLAY_ROTATION_PORTRAIT;
      else if (!strcmp(var.value, "landscape"))
         retro_display_rotation = DISPLAY_ROTATION_LANDSCAPE;
   }

   switch (retro_display_rotation)
   {
      case DISPLAY_ROTATION_PORTRAIT:
         if (!rotate_tall)
         {
            rotate_tall = true;
            rotate_display();
         }
         break;
      case DISPLAY_ROTATION_LANDSCAPE:
         if (rotate_tall)
         {
            rotate_tall = false;
            rotate_display();
         }
         break;
      default:
         break;
   }

   var.key = "wswan_rotate_keymap",
   var.value = NULL;

   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      if (!strcmp(var.value, "disabled"))
         rotate_joymap = 0;
      else if (!strcmp(var.value, "enabled"))
         rotate_joymap = 1;
      else if (!strcmp(var.value, "auto"))
         rotate_joymap = 2;
   }

   var.key = "wswan_mono_palette",
   var.value = NULL;

   prev_mono_pal_start = mono_pal_start;
   prev_mono_pal_end   = mono_pal_end;

   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
      find_mono_palette(var.value, &mono_pal_start, &mono_pal_end);

   if ((mono_pal_start != prev_mono_pal_start) ||
       (mono_pal_end   != prev_mono_pal_end))
      WSwan_SetMonoPalette(RETRO_PIX_DEPTH, mono_pal_start, mono_pal_end);

   var.key = "wswan_frameskip";
   var.value = NULL;

   prev_frameskip_type = frameskip_type;
   frameskip_type      = 0;

   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      if (strcmp(var.value, "auto") == 0)
         frameskip_type = 1;
      else if (strcmp(var.value, "manual") == 0)
         frameskip_type = 2;
   }

   var.key = "wswan_frameskip_threshold";
   var.value = NULL;

   frameskip_threshold = 33;

   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
      frameskip_threshold = strtol(var.value, NULL, 10);

   var.key = "wswan_60hz_mode";
   var.value = NULL;

   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      bool old_value = retro_60hz_enabled;

      /* Every retro_run has to cover the same emulated time while the link
       * port is attached, which leaves no room for a pulldown cadence */
      if (!strcmp(var.value, "disabled") || Comm_LinkAttached())
         retro_60hz_enabled = false;
      else if (!strcmp(var.value, "enabled"))
         retro_60hz_enabled = true;

      if (!startup && (old_value != retro_60hz_enabled))
      {
         update_video = true;
         update_60hz_mode = true;
      }
   }

   var.key = "wswan_sound_sample_rate";
   var.value = NULL;

   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      int old_value = RETRO_SAMPLE_RATE;

      RETRO_SAMPLE_RATE = atoi(var.value);
      RETRO_SAMPLE_RATE = (RETRO_SAMPLE_RATE < 11025) ?
            11025 : RETRO_SAMPLE_RATE;
      RETRO_SAMPLE_RATE = (RETRO_SAMPLE_RATE > 48000) ?
            48000 : RETRO_SAMPLE_RATE;

      if (!startup && (old_value != RETRO_SAMPLE_RATE))
      {
         update_audio = true;
         /* If audio sample rate changes, must reinitialise
          * 60Hz mode (will be a no-op if 60Hz mode is
          * currently inactive) */
         update_60hz_mode = true;
      }
   }

   var.key = "wswan_sound_low_pass";
   var.value = NULL;

   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
   {
      if (!strcmp(var.value, "disabled"))
         audio_low_pass_enabled = false;
      else if (!strcmp(var.value, "enabled"))
         audio_low_pass_enabled = true;
   }

   if (startup)
   {
      var.key = "wswan_gfx_colors";
      var.value = NULL;

      if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value)
      {
         if (!strcmp(var.value, "16bit"))
         {
            RETRO_PIX_BYTES = 2;
            RETRO_PIX_DEPTH = 16;
         }
         else if (!strcmp(var.value, "24bit"))
         {
            RETRO_PIX_BYTES = 4;
            RETRO_PIX_DEPTH = 24;
         }
      }
   }

   if (update_60hz_mode)
      retro_60hz_init();

   /* (Re)Initialise frameskipping, if required */
   if (startup ||
       (frameskip_type != prev_frameskip_type) ||
       update_60hz_mode)
      init_frameskip();
}

void retro_init(void)
{
   struct retro_log_callback log;
   if (environ_cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &log))
      log_cb = log.log;
   else 
      log_cb = NULL;

   frameskip_type             = 0;
   frameskip_threshold        = 0;
   frameskip_counter          = 0;
   retro_audio_buff_active    = false;
   retro_audio_buff_occupancy = 0;
   retro_audio_buff_underrun  = false;
   audio_latency              = 0;
   update_audio_latency       = false;
   audio_low_pass_enabled     = false;
   audio_low_pass_acc_left    = 0;
   audio_low_pass_acc_right   = 0;

   check_system_specs();
   check_variables(true);
   check_depth();

   if (environ_cb(RETRO_ENVIRONMENT_GET_INPUT_BITMASKS, NULL))
      libretro_supports_bitmasks = true;
}

void retro_reset(void)
{
   DoSimpleCommand(MDFN_MSC_RESET);
}

bool retro_load_game_special(unsigned a, const struct retro_game_info *b, size_t c)
{
   return false;
}

#define MAX_BUTTONS 11
static uint16_t input_buf;

bool retro_load_game(const struct retro_game_info *info)
{
   const struct retro_game_info_ext *info_ext = NULL;
   const uint8_t *rom_data;
   size_t rom_len;
   size_t frame_buf_size;
   bool persistent = false;
   const unsigned rot_angle = 0;

   struct retro_input_descriptor desc[] = {
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_LEFT, "X Cursor Left" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_UP, "X Cursor Up" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_DOWN, "X Cursor Down" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_RIGHT, "X Cursor Right" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L, "Y Cursor Left" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R2, "Y Cursor Up" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L2, "Y Cursor Down" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R, "Y Cursor Right" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A, "A" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B, "B" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_START, "Start" },
      { 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_SELECT, "Rotate screen + active D-Pad" },

      { 0 },
   };

   if (!info)
      return false;

   rom_data = (const uint8_t*)info->data;
   rom_len  = info->size;

   environ_cb(RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS, desc);

   if (environ_cb(RETRO_ENVIRONMENT_GET_GAME_INFO_EXT, &info_ext) &&
       info_ext && info_ext->persistent_data && info_ext->data)
   {
      rom_data   = (const uint8_t*)info_ext->data;
      rom_len    = info_ext->size;
      persistent = true;
   }

   if (!Load(rom_data, rom_len, persistent))
      goto error;

   chee = (uint8 *)&input_buf;

   frame_buf_size  = FB_WIDTH * FB_HEIGHT * sizeof(uint32_t);
   if (Comm_LinkAttach(environ_cb))
      frame_buf_size *= 2;
   else
      sram_seed_pending = false;
   frame_buf_index = 0;

#if defined(_3DS)
   frame_buf = (uint16_t*)linearMemAlign(frame_buf_size, 128);
#else
   frame_buf = (uint16_t*)calloc(1, frame_buf_size);
#endif

   if (!frame_buf)
      goto error;

   /* Check whether 'hardware' rotation (via frontend
    * gfx driver) is supported */
   hw_rotate_enabled = environ_cb(RETRO_ENVIRONMENT_SET_ROTATION, (void*)&rot_angle);

   rotate_tall = false;
   select_pressed_last_frame = false;
   rotate_joymap = 0;

   check_variables(false);
   /* The frontend has yet to ask for the timing this may have changed */
   update_video = false;

   retro_60hz_init();

   WSwan_SetPixelFormat(RETRO_PIX_DEPTH,
         mono_pal_start, mono_pal_end);
   WSwan_SetSoundRate(RETRO_SAMPLE_RATE);

   return true;

error:
   Comm_LinkDetach();
   CloseGame();
   frame_buf_free();
   return false;
}

void retro_unload_game(void)
{
   Comm_LinkDetach();
   CloseGame();

   frame_buf_free();
}

static void update_input(void)
{
   static unsigned map[2][11] = {
      {
         RETRO_DEVICE_ID_JOYPAD_UP,    /* X Cursor horizontal-layout games */
         RETRO_DEVICE_ID_JOYPAD_RIGHT, /* X Cursor horizontal-layout games */
         RETRO_DEVICE_ID_JOYPAD_DOWN,  /* X Cursor horizontal-layout games */
         RETRO_DEVICE_ID_JOYPAD_LEFT,  /* X Cursor horizontal-layout games */
         RETRO_DEVICE_ID_JOYPAD_R2,    /* Y Cursor UP vertical-layout games */
         RETRO_DEVICE_ID_JOYPAD_R,     /* Y Cursor RIGHT vertical-layout games */
         RETRO_DEVICE_ID_JOYPAD_L2,    /* Y Cursor DOWN vertical-layout games */
         RETRO_DEVICE_ID_JOYPAD_L,     /* Y Cursor LEFT vertical-layout games */
         RETRO_DEVICE_ID_JOYPAD_START,
         RETRO_DEVICE_ID_JOYPAD_A,
         RETRO_DEVICE_ID_JOYPAD_B,
      },
      {
         RETRO_DEVICE_ID_JOYPAD_Y,     /* X Cursor horizontal-layout games */
         RETRO_DEVICE_ID_JOYPAD_X,     /* X Cursor horizontal-layout games */
         RETRO_DEVICE_ID_JOYPAD_A,     /* X Cursor horizontal-layout games */
         RETRO_DEVICE_ID_JOYPAD_B,     /* X Cursor horizontal-layout games */
         RETRO_DEVICE_ID_JOYPAD_LEFT,  /* Y Cursor UP vertical-layout games */
         RETRO_DEVICE_ID_JOYPAD_UP,    /* Y Cursor RIGHT vertical-layout games */
         RETRO_DEVICE_ID_JOYPAD_RIGHT, /* Y Cursor DOWN vertical-layout games */
         RETRO_DEVICE_ID_JOYPAD_DOWN,  /* Y Cursor LEFT vertical-layout games */
         RETRO_DEVICE_ID_JOYPAD_START,
         RETRO_DEVICE_ID_JOYPAD_L,
         RETRO_DEVICE_ID_JOYPAD_R,
      }
   };
   unsigned i;
   int16_t bitmask = 0;
   bool select_button;
   bool joymap;
#ifdef MSB_FIRST
   union {
      uint8_t b[2];
      uint16_t s;
   } u;
#endif

   input_buf = 0;

   if (libretro_supports_bitmasks)
      bitmask = input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_MASK);
   else
   {
      for (i = 0; i < (RETRO_DEVICE_ID_JOYPAD_R3+1); i++)
         bitmask |= input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, i) ? 1 << i : 0;
   }

   select_button = bitmask & (1 << RETRO_DEVICE_ID_JOYPAD_SELECT);
   if ((retro_display_rotation == DISPLAY_ROTATION_MANUAL) &&
       select_button &&
       !select_pressed_last_frame)
   {
      rotate_tall = !rotate_tall;
      rotate_display();
   }
   select_pressed_last_frame = select_button;

   joymap = (rotate_joymap == 2) ? rotate_tall : (rotate_joymap ? true : false);

   for (i = 0; i < MAX_BUTTONS; i++)
      input_buf |= map[joymap][i] != -1u && ((1 << map[joymap][i]) & bitmask) ? (1 << i) : 0;

#ifdef MSB_FIRST
   u.s = input_buf;
   input_buf = u.b[0] | u.b[1] << 8;
#endif
}

void retro_run(void)
{
   int32_t total;
   int32_t frames_to_read;
   size_t pitch;
   void *frame;
   MDFN_Surface surface;
   EmulateSpecStruct spec;
   bool updated   = false;
   int skip_frame = 0;
   int update_sample_rate;

   saves_apply();

   if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE, &updated) && updated)
      check_variables(false);
   update_sample_rate = update_audio;

   input_poll_cb();

   update_input();

   /* Check whether current frame should
    * be skipped */
   if ((frameskip_type > 0) && retro_audio_buff_active)
   {
      switch (frameskip_type)
      {
         case 1: /* auto */
            skip_frame = retro_audio_buff_underrun ? 1 : 0;
            break;
         case 2: /* manual */
            skip_frame = (retro_audio_buff_occupancy < frameskip_threshold) ? 1 : 0;
            break;
         default:
            skip_frame = 0;
            break;
      }

      if (!skip_frame ||
          (frameskip_counter >= FRAMESKIP_MAX))
      {
         skip_frame        = 0;
         frameskip_counter = 0;
      }
      else
         frameskip_counter++;
   }

   /* If frameskip settings have changed, update
    * frontend audio latency */
   if (update_audio_latency)
   {
      environ_cb(RETRO_ENVIRONMENT_SET_MINIMUM_AUDIO_LATENCY,
            &audio_latency);
      update_audio_latency = false;
   }

   /* A borrowed framebuffer does not survive the video driver being
    * reinitialised by SET_SYSTEM_AV_INFO below, nor this retro_run. Only
    * with the link port attached can a frame take more than one. */
   frame        = frame_acquire(&surface,
         !skip_frame && !update_audio && !update_video &&
         (!Comm_LinkAttached() || wsAtFrameStart()), &pitch);
   spec.surface = &surface;

   if (retro_60hz_enabled)
   {
      /* If we are running in 60Hz mode, then:
       * - Audio data must be buffered
       * - On every 4th call of retro_run(), an
       *   extra frame must be emulated */

      /* Emulate 'force skipped frame' */
      if (retro_60hz_counter == 0)
      {
         Emulate(&spec, 1, update_sample_rate, frame, &pitch);
         update_sample_rate = 0;
      }

      /* Run 'regular' frame */
      frame = Emulate(&spec, skip_frame, update_sample_rate, frame, &pitch);

      retro_60hz_counter++;
   }
   else
      frame = Emulate(&spec, skip_frame, update_sample_rate, frame, &pitch);

   if (update_audio || update_video)
   {
      struct retro_system_av_info system_av_info;
      retro_get_system_av_info(&system_av_info);
      environ_cb(RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO, &system_av_info);
      update_audio = false;
      update_video = false;
   }

   if (rotate_tall && !hw_rotate_enabled)
      video_cb(frame, FB_HEIGHT, FB_WIDTH, pitch);
   else
      video_cb(frame, FB_WIDTH, FB_HEIGHT, pitch);

   frames_to_read = (audio_buf_write - audio_buf_read) >> 1;

   if (retro_60hz_enabled)
   {
      /* If we are running in 60Hz mode, then
       * read out the expected number of samples
       * on each frame plus empty the buffer at
       * the end of each 4/5 frame cycle */
      if (retro_60hz_counter >= RETRO_60HZ_CYCLE_INDEX)
         retro_60hz_counter = 0;
      else if (frames_to_read > audio_samples_per_frame)
         frames_to_read = audio_samples_per_frame;
   }

   for (total = 0; total < frames_to_read; )
      total += audio_batch_cb(
            audio_buf + audio_buf_read + (total << 1),
            frames_to_read - total);

   audio_buf_read += frames_to_read << 1;

   /* Queue drained: start over at the beginning */
   if (audio_buf_read == audio_buf_write)
   {
      audio_buf_read  = 0;
      audio_buf_write = 0;
   }
}

void retro_get_system_info(struct retro_system_info *info)
{
   memset(info, 0, sizeof(*info));
   info->library_name     = MEDNAFEN_CORE_NAME;
#ifndef GIT_VERSION
#define GIT_VERSION ""
#endif
   info->library_version  = MEDNAFEN_CORE_VERSION GIT_VERSION;
   info->need_fullpath    = false;
   info->valid_extensions = MEDNAFEN_CORE_EXTENSIONS;
   info->block_extract    = false;
}

void retro_get_system_av_info(struct retro_system_av_info *info)
{
   memset(info, 0, sizeof(*info));

   info->timing.fps               = retro_60hz_enabled ?
         RETRO_60HZ_FPS : MEDNAFEN_CORE_TIMING_FPS;
   info->timing.sample_rate       = RETRO_SAMPLE_RATE;

   if (hw_rotate_enabled || !rotate_tall)
   {
      info->geometry.base_width   = MEDNAFEN_CORE_GEOMETRY_BASE_W;
      info->geometry.base_height  = MEDNAFEN_CORE_GEOMETRY_BASE_H;
   }
   else
   {
      info->geometry.base_width   = MEDNAFEN_CORE_GEOMETRY_BASE_H;
      info->geometry.base_height  = MEDNAFEN_CORE_GEOMETRY_BASE_W;
   }

   info->geometry.max_width       = MEDNAFEN_CORE_GEOMETRY_MAX_W;
   if (hw_rotate_enabled)
      info->geometry.max_height   = MEDNAFEN_CORE_GEOMETRY_MAX_H;
   else
      info->geometry.max_height   = MEDNAFEN_CORE_GEOMETRY_MAX_W;

   if (rotate_tall)
      info->geometry.aspect_ratio = 1.0f / MEDNAFEN_CORE_GEOMETRY_ASPECT_RATIO;
   else
      info->geometry.aspect_ratio = MEDNAFEN_CORE_GEOMETRY_ASPECT_RATIO;
}

void retro_deinit(void)
{
   frame_buf_free();

   retro_60hz_enabled = false;

   libretro_supports_bitmasks = false;
}

unsigned retro_get_region(void)
{
   return RETRO_REGION_NTSC; /* No real regions of sorts for this handheld, so just set to NTSC. */
}

unsigned retro_api_version(void)
{
   return RETRO_API_VERSION;
}

void retro_set_controller_port_device(unsigned in_port, unsigned device) { }

void retro_set_environment(retro_environment_t cb)
{
   static const struct retro_system_content_info_override content_overrides[] = {
      { MEDNAFEN_CORE_EXTENSIONS, false, true },
      { NULL, false, false }
   };
   bool option_cats_supported = false;

   environ_cb = cb;

   libretro_set_core_options(environ_cb,
      &option_cats_supported);

   /* Asks for ROM images to stay in memory, so they need no copy */
   environ_cb(RETRO_ENVIRONMENT_SET_CONTENT_INFO_OVERRIDE,
         (void*)content_overrides);
}

void retro_set_audio_sample(retro_audio_sample_t cb)
{
}

void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb)
{
   audio_batch_cb = cb;
}

void retro_set_input_poll(retro_input_poll_t cb)
{
   input_poll_cb = cb;
}

void retro_set_input_state(retro_input_state_t cb)
{
   input_state_cb = cb;
}

void retro_set_video_refresh(retro_video_refresh_t cb)
{
   video_cb = cb;
}

size_t retro_serialize_size(void)
{
   StateMem st;

   st.data     = NULL;
   st.loc      = 0;
   st.len      = 0;
   st.capacity = 0;

   if (!MDFNSS_SaveSM(&st, 0, 0, NULL, NULL, NULL))
      return 0;

   return st.len;
}

bool retro_serialize(void *data, size_t size)
{
   StateMem st;

   /* A state from before the first frame has to lead to the same one */
   saves_apply();

   st.data     = (uint8_t*)data;
   st.loc      = 0;
   st.len      = 0;
   st.capacity = size;

   if (!MDFNSS_SaveSM(&st, 0, 0, NULL, NULL, NULL))
      return false;

   /* Frontends may hand over more than was asked for */
   if (size > st.len)
      memset(st.data + st.len, 0, size - st.len);

   return true;
}

bool retro_unserialize(const void *data, size_t size)
{
   StateMem st;

   sram_seed_pending = false;
   rtc_load_pending  = false;

   st.data     = (uint8_t*)data;
   st.loc      = 0;
   st.len      = size;
   st.capacity = 0;

   return MDFNSS_LoadSM(&st, 0, 0);
}

void *retro_get_memory_data(unsigned type)
{
   switch (type)
   {
      case RETRO_MEMORY_SAVE_RAM:
         if (wswan_is_ww)
            return WSwan_GetWWSaveBlock(NULL);
         else if (eeprom_size)
            return (uint8_t*)wsEEPROM;
         else if (SRAMSize)
            return wsSRAM;
         break;
      case RETRO_MEMORY_RTC:
         if (has_rtc)
            return WSwan_RTCSaveData();
         break;
      case RETRO_MEMORY_SYSTEM_RAM:
         return (uint8_t*)wsRAM;
      default:
         break;
   }

   return NULL;
}

size_t retro_get_memory_size(unsigned type)
{
   switch (type)
   {
      case RETRO_MEMORY_SAVE_RAM:
         if (wswan_is_ww)
         {
            uint32 ww_size = 0;
            WSwan_GetWWSaveBlock(&ww_size);
            return ww_size;
         }
         else if (eeprom_size)
            return eeprom_size;
         else if (SRAMSize)
            return SRAMSize;
         break;
      case RETRO_MEMORY_RTC:
         if (has_rtc)
            return RTC_SAVE_SIZE;
         break;
      case RETRO_MEMORY_SYSTEM_RAM:
         return sizeof(wsRAM);
      default:
         break;
   }

   return 0;
}

void retro_cheat_reset(void)
{
   cheat_count = 0;
}

/* Accepts multi-part codes separated by any of "+,;._ ", each
 * part being a raw RAM patch "AAAA:VV" / "AAAAA:VV" (hex address,
 * hex byte), matching the convention used by the other Beetle
 * cores. Addresses are internal RAM at 0x0000-0xFFFF, cartridge
 * SRAM linearly at 0x10000 onward.
 *
 * Parsed in a single pass with no library calls and no bounded
 * intermediate copy, so codes of any length work (the previous
 * strtok-based version silently truncated multi-part codes at
 * 256 characters). */

static INLINE int cheat_hex_digit(char c)
{
   if (c >= '0' && c <= '9')
      return c - '0';
   if (c >= 'A' && c <= 'F')
      return c - 'A' + 10;
   if (c >= 'a' && c <= 'f')
      return c - 'a' + 10;
   return -1;
}

static INLINE int cheat_is_sep(char c)
{
   return (c == '+' || c == ',' || c == ';' || c == '.' ||
           c == '_' || c == ' ');
}

void retro_cheat_set(unsigned index, bool enabled, const char *code)
{
   const char *p = code;

   (void)index;

   if (!code || !enabled)
      return;

   while (*p)
   {
      uint32 a       = 0;
      uint32 v       = 0;
      int addr_chars = 0;
      int val_chars  = 0;
      int valid      = 1;
      const char *part_start;
      int d;

      while (cheat_is_sep(*p))
         p++;
      if (!*p)
         break;
      part_start = p;

      /* hex address, 1-6 digits */
      while ((d = cheat_hex_digit(*p)) >= 0)
      {
         if (addr_chars >= 6)
         {
            valid = 0;
            break;
         }
         a = (a << 4) | (uint32)d;
         addr_chars++;
         p++;
      }
      if (!addr_chars || addr_chars > 5)
         valid = 0;

      if (valid && *p == ':')
         p++;
      else
         valid = 0;

      /* value: exactly two hex digits */
      if (valid)
      {
         while ((d = cheat_hex_digit(*p)) >= 0)
         {
            if (val_chars >= 2)
            {
               valid = 0;
               break;
            }
            v = (v << 4) | (uint32)d;
            val_chars++;
            p++;
         }
         if (val_chars != 2)
            valid = 0;
      }

      /* the part must end exactly at a separator or the end */
      if (valid && *p && !cheat_is_sep(*p))
         valid = 0;

      if (valid)
      {
         /* RAM, or SRAM when the cart has any */
         if (a < 0x10000 || (SRAMSize && a >= 0x10000 &&
               a < 0x10000 + SRAMSize))
         {
            if (!cheat_add(a, (uint8)v))
            {
               if (log_cb)
                  log_cb(RETRO_LOG_WARN, "Failed to set cheat: %05X:%02X\n", a, v);
            }
         }
         else if (log_cb)
            log_cb(RETRO_LOG_WARN, "Cheat address out of range: %05X:%02X\n", a, v);
      }
      else if (log_cb)
         log_cb(RETRO_LOG_WARN, "Invalid cheat code part: '%.16s'\n", part_start);

      /* advance to the next separator (recovers from junk parts) */
      while (*p && !cheat_is_sep(*p))
         p++;
   }
}
