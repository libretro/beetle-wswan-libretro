/* Whole core through the libretro API: savestates, audio and video output. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libretro.h>

#define ROM_SIZE   65536
#define GUARD      64
#define LENT_PITCH 1024
#define LENT_ROWS  224

typedef struct
{
   unsigned long video_hash;
   unsigned long audio_hash;
   long video_frames;
   long audio_frames;
   long lent_frames;
   int peak[2];
} output_t;

static unsigned char rom[ROM_SIZE];
static const unsigned char *image = rom; /* What start() loads */
static size_t image_size = ROM_SIZE;
static unsigned char lent[LENT_ROWS * LENT_PITCH];
static unsigned short screen[224 * 224];
static unsigned screen_w, screen_h;
static output_t out;
static const char *opt_60hz   = "enabled";
static const char *opt_rotate = "landscape";
/* A link bus with a peer that returns every byte sent, LINK_ECHO ticks
 * after it arrived */
#define LINK_SPAN  (159 * 256)
#define LINK_ECHO  100
#define LINK_QUEUE 16

typedef struct
{
   uint64_t tick[LINK_QUEUE];
   uint64_t local, promise, grant, frame_start;
   uint64_t last_stamp, min_gap;
   unsigned char value[LINK_QUEUE];
   unsigned queued;
   unsigned sent;
   unsigned breaches;
   int cabled;
   int attached;
   int started; /* the first advance of this retro_run was made */
} link_t;

static link_t bus;
static int offer_link;
static int hold_a;
static long audio_limit; /* Frames to hash, 0 for all */
static int lend;
static int lend_rom;
static struct retro_game_info_ext rom_ext;
static int lent_fill;
static int failures;

static void check(int ok, const char *what)
{
   printf("%s: %s\n", ok ? "ok  " : "FAIL", what);
   if (!ok)
      failures++;
}

static retro_link_port_t *link_attach(unsigned port, const char *protocol_id,
      uint64_t clock_rate)
{
   if (port != 0 || strcmp(protocol_id, "ws-sio") || clock_rate != 3072000)
      return NULL;
   bus.attached = 1;
   return (retro_link_port_t*)&bus;
}

static void link_detach(retro_link_port_t *port)
{
   (void)port;
   bus.attached = 0;
}

static int link_peers(retro_link_port_t *port, unsigned *count)
{
   (void)port;
   if (count)
      *count = bus.cabled ? 2 : 0;
   return bus.cabled ? 0 : -1;
}

static bool link_send(retro_link_port_t *port, uint64_t tick, unsigned to,
      const void *buf, size_t len)
{
   (void)port;
   if (tick < bus.promise || to != RETRO_LINK_BROADCAST || len != 1
         || !bus.cabled || bus.queued == LINK_QUEUE)
   {
      bus.breaches++;
      return false;
   }
   if (bus.sent && tick - bus.last_stamp < bus.min_gap)
      bus.min_gap = tick - bus.last_stamp;
   bus.last_stamp         = tick;
   bus.tick[bus.queued]   = tick + LINK_ECHO;
   bus.value[bus.queued]  = *(const unsigned char*)buf;
   bus.queued++;
   bus.sent++;
   return true;
}

static const void *link_peek(retro_link_port_t *port, uint64_t *tick,
      unsigned *from, size_t *len)
{
   (void)port;
   if (len)
      *len = 0;
   if (!bus.queued || bus.tick[0] >= bus.grant)
      return NULL;
   if (tick)
      *tick = bus.tick[0];
   if (from)
      *from = 1;
   if (len)
      *len = 1;
   return &bus.value[0];
}

static bool link_recv(retro_link_port_t *port, uint64_t *tick, unsigned *from,
      void *buf, size_t *len)
{
   const unsigned char *msg = (const unsigned char*)link_peek(port, tick, from, NULL);
   if (!msg)
      return false;
   if (buf)
      *(unsigned char*)buf = *msg;
   if (len)
      *len = 1;
   bus.queued--;
   memmove(&bus.tick[0], &bus.tick[1], bus.queued * sizeof(bus.tick[0]));
   memmove(&bus.value[0], &bus.value[1], bus.queued);
   return true;
}

static uint64_t link_advance(retro_link_port_t *port, uint64_t local,
      uint64_t promise, uint64_t request, uint32_t *wake_flags)
{
   (void)port;
   if (wake_flags)
      *wake_flags = RETRO_LINK_WAKE_NONE;
   if (!bus.started)
   {
      bus.frame_start = local;
      bus.started     = 1;
   }
   else if (local < bus.local || promise < bus.promise
         || (bus.cabled && local > bus.grant))
      bus.breaches++;
   if (promise < local || request > promise || request < local
         || request > bus.frame_start + LINK_SPAN)
      bus.breaches++;
   bus.local   = local;
   bus.promise = promise;
   bus.grant   = bus.cabled ? request : RETRO_LINK_UNBOUNDED;
   return bus.grant;
}

static void link_advance_multi(struct retro_link_wait *const *waits, unsigned count)
{
   (void)waits; (void)count;
   bus.breaches++;
}

static bool environ_cb(unsigned cmd, void *data)
{
   switch (cmd)
   {
      case RETRO_ENVIRONMENT_GET_VARIABLE:
      {
         struct retro_variable *var = (struct retro_variable*)data;
         var->value = NULL;
         if (!strcmp(var->key, "wswan_60hz_mode"))
            var->value = opt_60hz;
         else if (!strcmp(var->key, "wswan_rotate_display"))
            var->value = opt_rotate;
         else if (!strcmp(var->key, "wswan_gfx_colors"))
            var->value = "16bit";
         return var->value != NULL;
      }
      case RETRO_ENVIRONMENT_GET_LINK_INTERFACE:
      {
         struct retro_link_interface *link = (struct retro_link_interface*)data;
         if (!offer_link)
            return false;
         link->interface_version = 1;
         link->attach            = link_attach;
         link->detach            = link_detach;
         link->peers             = link_peers;
         link->send_msg          = link_send;
         link->recv_msg          = link_recv;
         link->advance           = link_advance;
         link->advance_multi     = link_advance_multi;
         link->peek              = link_peek;
         return true;
      }
      case RETRO_ENVIRONMENT_GET_GAME_INFO_EXT:
         if (!lend_rom)
            return false;
         rom_ext.data                                   = rom;
         rom_ext.size                                   = sizeof(rom);
         rom_ext.persistent_data                        = true;
         *(const struct retro_game_info_ext**)data = &rom_ext;
         return true;
      case RETRO_ENVIRONMENT_GET_CURRENT_SOFTWARE_FRAMEBUFFER:
      {
         struct retro_framebuffer *fb = (struct retro_framebuffer*)data;
         if (!lend)
            return false;
         memset(lent, lent_fill, sizeof(lent));
         fb->data         = lent;
         fb->pitch        = LENT_PITCH;
         fb->format       = RETRO_PIXEL_FORMAT_RGB565;
         fb->memory_flags = RETRO_MEMORY_TYPE_CACHED;
         return true;
      }
      default:
         break;
   }
   return false;
}

static void video_cb(const void *data, unsigned width, unsigned height, size_t pitch)
{
   unsigned x, y;

   out.video_frames++;
   if (data == lent)
      out.lent_frames++;
   if (!data)
      return;

   screen_w = width;
   screen_h = height;
   for (y = 0; y < height; y++)
   {
      memcpy(screen + y * width, (const char*)data + y * pitch, width * 2);
      for (x = 0; x < width; x++)
         out.video_hash = (out.video_hash * 31 + screen[y * width + x]) & 0xFFFFFFFFul;
   }
}

static size_t audio_batch_cb(const int16_t *data, size_t frames)
{
   size_t i;
   for (i = 0; i < frames * 2; i++)
   {
      if (audio_limit && out.audio_frames + (long)(i / 2) >= audio_limit)
         break;
      if (abs(data[i]) > out.peak[i & 1])
         out.peak[i & 1] = abs(data[i]);
      out.audio_hash = (out.audio_hash * 31 + (unsigned short)data[i]) & 0xFFFFFFFFul;
   }
   out.audio_frames += (long)frames;
   return frames;
}

static void audio_cb(int16_t left, int16_t right) { (void)left; (void)right; }
static void input_poll_cb(void) { }
static int16_t input_state_cb(unsigned port, unsigned device, unsigned index, unsigned id)
{
   (void)index;
   return hold_a && !port && device == RETRO_DEVICE_JOYPAD && id == RETRO_DEVICE_ID_JOYPAD_A;
}

static unsigned emit(unsigned pos, const char *bytes, unsigned len)
{
   memcpy(rom + pos, bytes, len);
   return pos + len;
}

static unsigned emit_out(unsigned pos, int port, int val)
{
   rom[pos++] = 0xB0;               /* mov al, val */
   rom[pos++] = (unsigned char)val;
   rom[pos++] = 0xE6;               /* out port, al */
   rom[pos++] = (unsigned char)port;
   return pos;
}

/* Pseudo-random tiles, maps, sprites and waveforms, with scrolling and
 * pitch sweeps. With short_vblank the line count also changes all the time. */
static void make_rom(int short_vblank)
{
   unsigned i, loop, pos = 0;
   unsigned long seed    = 1;

   for (i = 0; i < ROM_SIZE; i++)
   {
      seed   = (seed * 1103515245ul + 12345ul) & 0x7FFFFFFFul;
      rom[i] = (unsigned char)(seed >> 16);
   }

   /* cld; cli; es = ss = 0; sp = 2000; ds = F000; copy 3000 bytes to 2000 */
   pos = emit(pos, "\xFC\xFA\x31\xC0\x8E\xC0\x8E\xD0\xBC\x00\x20\xB8\x00\xF0\x8E\xD8", 16);
   pos = emit(pos, "\xBE\x00\x40\xBF\x00\x20\xB9\x00\x18\xF3\xA5\x31\xC0\x8E\xD8", 15);
   pos = emit_out(pos, 0x04, 0x10);
   pos = emit_out(pos, 0x05, 0);
   pos = emit_out(pos, 0x06, 0x60);
   pos = emit_out(pos, 0x07, 0x54);
   for (i = 0x1C; i < 0x40; i++)
      pos = emit_out(pos, i, i * 73);
   pos = emit_out(pos, 0x8F, 0x80);
   for (i = 0; i < 4; i++)
   {
      pos = emit_out(pos, 0x88 + i, 0xA7);
      pos = emit_out(pos, 0x81 + i * 2, 3 + i);
   }
   pos = emit_out(pos, 0x91, 9);
   pos = emit_out(pos, 0x90, 0x0F);
   pos = emit_out(pos, 0x00, 0x07);
   loop = pos;
   /* bx++; ax = bx; out 80, 84, 10; [2400] = bx */
   pos = emit(pos, "\x43\x89\xD8\xE6\x80\xE6\x84\xE6\x10\x89\x1E\x00\x24", 13);
   if (short_vblank) /* al = (al & 3F) + 90; out 16 */
      pos = emit(pos, "\x24\x3F\x04\x90\xE6\x16", 6);
   pos = emit(pos, "\xB9\x40\x01\xE2\xFE\xEB", 6);
   rom[pos] = (unsigned char)(loop - (pos + 1));

   memset(rom + ROM_SIZE - 16, 0, 16);
   emit(ROM_SIZE - 16, "\xEA\x00\x00\x00\xF0", 5);
}

/* Ends in a self-jump; ds = es = ss = 0 */
static unsigned begin_program(void)
{
   memset(rom, 0x90, ROM_SIZE);
   memset(rom + ROM_SIZE - 16, 0, 16);
   emit(ROM_SIZE - 16, "\xEA\x00\x00\x00\xF0", 5);
   return emit(0, "\xFC\xFA\x31\xC0\x8E\xD8\x8E\xC0\x8E\xD0", 10);
}

/* 2bpp color mode with a background map of tiles from the second bank,
 * whose pixels at 4000-5FFF change all the time. */
static void make_tile_bank_rom(void)
{
   unsigned i, loop;
   unsigned pos = begin_program();

   pos = emit_out(pos, 0x60, 0x80);
   pos = emit_out(pos, 0x07, 0x01);
   /* di = 800, cx = 400, ax = 2000, rep stosw */
   pos  = emit(pos, "\xBF\x00\x08\xB9\x00\x04\xB8\x00\x20\xF3\xAB", 11);
   for (i = 0; i < 4; i++) /* [FE00 + i * 2] = a different color each */
   {
      pos        = emit(pos, "\xC7\x06", 2);
      rom[pos++] = (unsigned char)(i * 2);
      rom[pos++] = 0xFE;
      rom[pos++] = (unsigned char)(i * 0x45);
      rom[pos++] = (unsigned char)(i * 3);
   }
   pos  = emit_out(pos, 0x00, 0x01);
   loop = pos;
   /* bx++; [4000] = bx; [4008] = bx; cx = 400; loop $ */
   pos  = emit(pos, "\x43\x89\x1E\x00\x40\x89\x1E\x08\x40\xB9\x00\x04\xE2\xFE\xEB", 15);
   rom[pos] = (unsigned char)(loop - (pos + 1));
}

/* out port, ax */
static unsigned emit_out_word(unsigned pos, int port, int val)
{
   rom[pos++] = 0xB8;               /* mov ax, val */
   rom[pos++] = (unsigned char)val;
   rom[pos++] = (unsigned char)(val >> 8);
   rom[pos++] = 0xE7;
   rom[pos++] = (unsigned char)port;
   return pos;
}

/* [addr] = the word at the EEPROM address that command reads */
static unsigned emit_eeprom_read(unsigned pos, int command, int addr)
{
   pos        = emit_out_word(pos, 0xC6, command);
   pos        = emit_out(pos, 0xC8, 0x10);
   pos        = emit(pos, "\xE5\xC4\xA3", 3);
   rom[pos++] = (unsigned char)addr;
   rom[pos++] = (unsigned char)(addr >> 8);
   return pos;
}

/* Writes A55A to an address past the end of the array before and after
 * allowing writes, reads it back to 1000 and 1002, and erases it */
static void make_eeprom_rom(int save_type)
{
   unsigned pos = begin_program();

   pos = emit_out_word(pos, 0xC4, 0xA55A);
   pos = emit_out_word(pos, 0xC6, 0x17FF);
   pos = emit_out(pos, 0xC8, 0x20);
   pos = emit_eeprom_read(pos, 0x1BFF, 0x1000);
   pos = emit_out_word(pos, 0xC6, 0x1300);
   pos = emit_out(pos, 0xC8, 0x40);
   pos = emit_out_word(pos, 0xC6, 0x17FF);
   pos = emit_out(pos, 0xC8, 0x20);
   pos = emit_eeprom_read(pos, 0x1BFF, 0x1002);
   pos = emit_out_word(pos, 0xC6, 0x1FFF);
   pos = emit_out(pos, 0xC8, 0x40);
   pos = emit_eeprom_read(pos, 0x1BFF, 0x1004);
   pos = emit(pos, "\xE4\xC8\xA2\x06\x10", 5);            /* [1006] = in C8 */
   pos = emit(pos, "\xE4\xC8\xA8\x02\x74\xFA", 6);        /* until it is ready */
   pos = emit(pos, "\xE4\xC8\xA2\x07\x10", 5);            /* [1007] = in C8 */
   emit(pos, "\xEB\xFE", 2);
   rom[ROM_SIZE - 5] = (unsigned char)save_type;
}

/* Sends 0, 1, 2... as fast as the port takes them and stores what arrives
 * from 3000 on, with the end of it at 1004. With drift, the line count
 * changes all the time. */
static void make_serial_rom(int control, int drift)
{
   unsigned loop, jump;
   unsigned pos = begin_program();

   pos  = emit_out(pos, 0xB3, 0x20);
   pos  = emit_out(pos, 0xB3, control);
   pos  = emit(pos, "\xBF\x00\x30\x30\xDB", 5);           /* di = 3000; bl = 0 */
   loop = pos;
   /* if B3 & 1: [di++] = B1; [1004] = di */
   pos  = emit(pos, "\xE4\xB3\xA8\x01\x74\x07\xE4\xB1\xAA\x89\x3E\x04\x10", 13);
   pos  = emit(pos, "\xE4\xB3\xA8\x04\x74", 5);           /* if B3 & 4: */
   jump = pos++;
   rom[jump] = (unsigned char)(loop - pos);
   pos  = emit(pos, "\x88\xD8\xE6\xB1\xFE\xC3", 6);       /* B1 = bl++ */
   if (drift)
      pos = emit(pos, "\x88\xD8\x24\x3F\x04\x90\xE6\x16", 8);
   pos  = emit(pos, "\xEB", 1);
   rom[pos] = (unsigned char)(loop - (pos + 1));
}

/* Sends from the send-ready interrupt alone, which has to come although
 * nothing was sent before. Nothing reads what arrives. [1000] counts. */
static void make_serial_irq_rom(void)
{
   unsigned pos = begin_program();

   pos = emit(pos, "\xC7\x06\x00\x01\x00\x04", 6);        /* vector 40: F000:0400 */
   pos = emit(pos, "\xC7\x06\x02\x01\x00\xF0", 6);
   pos = emit_out(pos, 0xB0, 0x40);
   pos = emit_out(pos, 0xB2, 0x01);
   pos = emit(pos, "\xBC\x00\x20", 3);                    /* sp = 2000 */
   pos = emit_out(pos, 0xB3, 0xC0);
   emit(pos, "\xFB\xF4\xEB\xFD", 4);                      /* sti; hlt; jmp */
   /* B1 = al; [1000]++; B6 = 1; iret */
   emit(0x400, "\xE6\xB1\xFF\x06\x00\x10\xB0\x01\xE6\xB6\xCF", 11);
}

static void start(void)
{
   struct retro_game_info game;

   memset(&game, 0, sizeof(game));
   game.path = "test.ws";
   game.data = image;
   game.size = image_size;

   retro_set_environment(environ_cb);
   retro_set_video_refresh(video_cb);
   retro_set_audio_sample(audio_cb);
   retro_set_audio_sample_batch(audio_batch_cb);
   retro_set_input_poll(input_poll_cb);
   retro_set_input_state(input_state_cb);
   retro_init();
   if (!retro_load_game(&game))
   {
      printf("FAIL: game does not load\n");
      exit(1);
   }
   memset(&out, 0, sizeof(out));
}

static void stop(void)
{
   retro_unload_game();
   retro_deinit();
}

static void run(int frames)
{
   while (frames-- > 0)
   {
      bus.started = 0;
      retro_run();
      /* The frame-end publish */
      if (bus.attached && bus.local != bus.frame_start + LINK_SPAN)
         bus.breaches++;
   }
}

static int is_filled(const unsigned char *p, size_t len, int val)
{
   while (len--)
      if (*p++ != val)
         return 0;
   return 1;
}

static void test_states(void)
{
   size_t size, i;
   unsigned char *first, *a, *b;
   output_t direct;
   int frame, same = 1;

   start();
   size  = retro_serialize_size();
   first = (unsigned char*)malloc(size + GUARD);
   a     = (unsigned char*)malloc(size + GUARD);
   b     = (unsigned char*)malloc(size + GUARD);

   retro_serialize(first, size);

   for (frame = 1; frame <= 12; frame++)
   {
      int j;
      retro_unserialize(first, size);
      run(frame);
      retro_serialize(a, size);
      retro_unserialize(first, size);
      for (j = 0; j < frame; j++)
      {
         run(1);
         retro_serialize(b, size);
      }
      same &= !memcmp(a, b, size);
   }
   check(same, "states do not depend on earlier saves");

   retro_unserialize(first, size);
   run(6);
   retro_serialize(b, size);
   memset(&out, 0, sizeof(out));
   run(30);
   direct = out;
   retro_serialize(a, size);
   retro_unserialize(b, size);
   memset(&out, 0, sizeof(out));
   run(30);
   retro_serialize(b, size);
   check(!memcmp(a, b, size), "rollback reproduces the state");
   check(!memcmp(&direct, &out, sizeof(out)), "rollback reproduces video and audio");

   memset(b, 0xAA, size + GUARD);
   check(retro_serialize(b, size + GUARD) && !memcmp(a, b, size) &&
         is_filled(b + size, GUARD, 0), "excess buffer space is cleared");

   memset(b, 0xAA, size + GUARD);
   check(!retro_serialize(b, size - 100) &&
         is_filled(b + size - 100, 100 + GUARD, 0xAA),
         "a short buffer fails without being overrun");

   /* LRAV is the last section */
   for (i = size - 36; i > 0 && memcmp(a + i, "LRAV\0\0\0\0", 8); i--);
   retro_unserialize(first, size);
   check(i > 0 && retro_unserialize(a, i), "state without the LRAV section loads");
   retro_serialize(b, size);
   check(!memcmp(a, b, i), "state without the LRAV section is applied");

   check(!retro_unserialize(a, 20), "truncated header is rejected");

   /* File header, section name, then the size of the first section */
   memcpy(b, a, size);
   memset(b + 32 + 32, 0xFF, 4);
   check(!retro_unserialize(b, size), "oversized section is rejected");

   free(first);
   free(a);
   free(b);
   stop();
}

static void test_audio(void)
{
   output_t hz60;

   start();
   run(400);
   hz60 = out;
   stop();

   opt_60hz = "disabled";
   start();
   run(500);
   stop();
   opt_60hz = "enabled";

   check(hz60.video_frames == 400 && out.video_frames == 500,
         "one video frame per retro_run");
   /* 400 frames at 60Hz cover the same emulated time as 500 at 75Hz */
   check(hz60.audio_frames == out.audio_frames && hz60.audio_hash == out.audio_hash,
         "60Hz mode outputs the same audio stream");
}

static void test_video(void)
{
   static unsigned short landscape[224 * 144];
   output_t own;
   unsigned x, y;
   int same = 1;

   start();
   run(60);
   own = out;
   memcpy(landscape, screen, sizeof(landscape));
   stop();

   lend = 1;
   start();
   run(60);
   check(out.lent_frames == 60, "lent framebuffer is used");
   check(own.video_hash == out.video_hash, "lent framebuffer gets the same picture");
   stop();
   lend = 0;

   opt_rotate = "portrait";
   start();
   run(60);
   own = out;
   for (y = 0; y < 144; y++)
      for (x = 0; x < 224; x++)
         same &= screen[y + (223 - x) * 144] == landscape[y * 224 + x];
   check(screen_w == 144 && screen_h == 224 && same, "portrait picture is rotated");
   stop();

   lend = 1;
   start();
   run(60);
   check(out.lent_frames == 60 && own.video_hash == out.video_hash,
         "lent portrait framebuffer gets the same picture");
   stop();
   lend       = 0;
   opt_rotate = "landscape";

   /* The line counter now skips the first lines of some frames */
   make_rom(1);
   lend      = 1;
   lent_fill = 0x00;
   start();
   run(200);
   own = out;
   stop();
   lent_fill = 0xFF;
   start();
   run(200);
   check(own.video_hash == out.video_hash, "every pixel is written on every frame");
   stop();
   lend = 0;
}

static void test_tile_cache(void)
{
   size_t size;
   unsigned char *state;
   unsigned long shown;
   output_t direct;

   make_tile_bank_rom();
   start();
   size  = retro_serialize_size();
   state = (unsigned char*)malloc(size);
   run(10);
   retro_serialize(state, size);
   memset(&out, 0, sizeof(out));
   run(1);
   shown  = out.video_hash;
   direct = out;
   run(5);
   check(out.video_hash != shown, "picture changes with the tiles");
   retro_unserialize(state, size);
   memset(&out, 0, sizeof(out));
   run(1);
   check(out.video_hash == direct.video_hash, "tiles in the second bank are kept current");
   free(state);
   stop();
}

static void test_eeprom(void)
{
   const unsigned char *ram;

   make_eeprom_rom(0);
   start();
   run(1);
   ram = (const unsigned char*)retro_get_memory_data(RETRO_MEMORY_SYSTEM_RAM);
   check(ram[0x1002] == 0 && ram[0x1003] == 0, "absent EEPROM does not store anything");
   stop();

   make_eeprom_rom(0x10);
   start();
   run(1);
   ram = (const unsigned char*)retro_get_memory_data(RETRO_MEMORY_SYSTEM_RAM);
   check(ram[0x1000] == 0 && ram[0x1001] == 0, "EEPROM is locked at first");
   check(ram[0x1002] == 0x5A && ram[0x1003] == 0xA5, "EEPROM addresses wrap");
   check(ram[0x1004] == 0xFF && ram[0x1005] == 0xFF, "EEPROM can be erased");
   check(ram[0x1006] == 0x01 && ram[0x1007] == 0x03, "EEPROM takes time to answer");
   stop();
}

static void test_rom_image(void)
{
   static unsigned char saved[ROM_SIZE];
   output_t reference;

   make_rom(0);
   memcpy(saved, rom, sizeof(rom));
   start();
   memset(rom, 0xFF, sizeof(rom));
   run(60);
   reference = out;
   stop();

   memcpy(rom, saved, sizeof(rom));
   start();
   run(60);
   check(!memcmp(&reference, &out, sizeof(out)), "passing ROM data is copied");
   stop();

   lend_rom = 1;
   start();
   run(60);
   check(!memcmp(&reference, &out, sizeof(out)), "persistent ROM data gives the same output");
   check(!memcmp(rom, saved, sizeof(rom)), "persistent ROM data is not written to");
   stop();
   lend_rom = 0;
}

static void test_cheats(void)
{
   const unsigned char *ram;
   const unsigned char *sram;

   begin_program();
   emit(10, "\xEB\xFE", 2);
   rom[ROM_SIZE - 5] = 0x01; /* 8KB of SRAM */
   start();
   ram  = (const unsigned char*)retro_get_memory_data(RETRO_MEMORY_SYSTEM_RAM);
   sram = (const unsigned char*)retro_get_memory_data(RETRO_MEMORY_SAVE_RAM);
   retro_cheat_reset();
   retro_cheat_set(0, true, "01234:56+11FFF:78");
   retro_cheat_set(1, true, "12000:9A");
   run(1);
   check(ram[0x1234] == 0x56, "cheat is applied to RAM");
   check(retro_get_memory_size(RETRO_MEMORY_SAVE_RAM) == 0x2000 && sram[0x1FFF] == 0x78,
         "cheat is applied to SRAM");
   retro_cheat_reset();
   stop();
}

/* Bytes stored by make_serial_rom()'s program, -1 if one is out of order */
static int serial_received(void)
{
   const unsigned char *ram = (const unsigned char*)
      retro_get_memory_data(RETRO_MEMORY_SYSTEM_RAM);
   int end = ram[0x1004] | (ram[0x1005] << 8);
   int i;

   for (i = 0x3000; i < end; i++)
      if (ram[i] != (unsigned char)(i - 0x3000))
         return -1;
   return end ? end - 0x3000 : 0;
}

static void start_linked(int cabled)
{
   memset(&bus, 0, sizeof(bus));
   bus.cabled  = cabled;
   bus.min_gap = LINK_SPAN;
   offer_link  = 1;
   start();
}

static void stop_linked(void)
{
   stop();
   offer_link = 0;
}

static void test_link(void)
{
   struct retro_system_av_info av;
   const unsigned char *ram;
   unsigned char *state, *later;
   size_t size;
   link_t saved;
   output_t direct;
   int received;

   make_serial_rom(0x80, 0);
   start();
   run(20);
   check(!bus.attached && serial_received() == 0, "nothing is received without a cable");
   stop();

   start_linked(1);
   retro_get_system_av_info(&av);
   check(bus.attached && av.timing.fps > 75.0, "linked consoles run at 75Hz");
   run(50);
   received = serial_received();
   /* 50 * 40704 ticks at 3200 a byte and up to 128 until the port is polled */
   check(received >= 610 && received <= 636, "9600 baud stream arrives whole and in order");
   check(bus.min_gap >= 3200, "9600 baud bytes are ten bits apart");
   check(!bus.breaches, "9600 baud keeps to the link contract");
   check(out.video_frames == 50, "one video frame per retro_run while linked");
   stop_linked();
   check(!bus.attached, "port is detached with the game");

   make_serial_rom(0xC0, 1);
   start_linked(1);
   run(40);
   received = serial_received();
   /* 40 * 40704 ticks at 800 a byte, less what the program itself takes */
   check(received >= 1900 && received <= 2036, "38400 baud stream arrives whole and in order");
   check(bus.min_gap >= 800 && !bus.breaches, "38400 baud keeps to the link contract");

   size  = retro_serialize_size();
   state = (unsigned char*)malloc(size);
   later = (unsigned char*)malloc(size);
   retro_serialize(state, size);
   saved = bus;
   memset(&out, 0, sizeof(out));
   run(30);
   direct = out;
   retro_serialize(later, size);
   retro_unserialize(state, size);
   bus = saved;
   memset(&out, 0, sizeof(out));
   run(30);
   retro_serialize(state, size);
   check(!memcmp(state, later, size) && out.audio_hash == direct.audio_hash,
         "rollback reproduces a linked session");
   check(out.video_frames == 30 && !bus.breaches, "frames that drift keep to the span");
   free(state);
   free(later);

   received   = serial_received();
   bus.cabled = 0;
   run(5);
   bus.queued = 0;
   bus.cabled = 1;
   run(5);
   check(serial_received() == -1 && !bus.breaches, "bytes are lost while the cable is out");
   stop_linked();

   make_serial_irq_rom();
   start_linked(1);
   run(10);
   ram = (const unsigned char*)retro_get_memory_data(RETRO_MEMORY_SYSTEM_RAM);
   check((ram[0x1000] | (ram[0x1001] << 8)) >= 470, "send-ready interrupt is a level");
   check(bus.sent >= 470 && !bus.breaches, "interrupt driven sending runs at full rate");
   stop_linked();
}

/* An idle cartridge with 8KB of SRAM */
static void make_sram_rom(int checksum)
{
   emit(begin_program(), "\xEB\xFE", 2);
   rom[ROM_SIZE - 10] = 0x01;
   rom[ROM_SIZE - 8]  = 0x29;
   rom[ROM_SIZE - 5]  = 0x01;
   rom[ROM_SIZE - 2]  = (unsigned char)checksum;
   rom[ROM_SIZE - 1]  = (unsigned char)(checksum >> 8);
}

static int sram_seeded(void)
{
   const unsigned char *sram = (const unsigned char*)
      retro_get_memory_data(RETRO_MEMORY_SAVE_RAM);
   return !memcmp(sram + 0x3C, "\xB0\x09\xC0\x0A", 4)
         && is_filled(sram, 0x3C, 0) && is_filled(sram + 0x40, 0x2000 - 0x40, 0);
}

static int sram_blank(void)
{
   return is_filled((const unsigned char*)
         retro_get_memory_data(RETRO_MEMORY_SAVE_RAM), 0x2000, 0);
}

static void test_sram_seed(void)
{
   unsigned char *sram, *blank, *seeded;
   size_t size;

   make_sram_rom(0xFD2E);
   start_linked(1);
   check(sram_blank(), "SRAM is not written before the save is in");
   /* The frontend copies the save file in here */
   memset(retro_get_memory_data(RETRO_MEMORY_SAVE_RAM), 0, 0x2000);
   run(1);
   check(sram_seeded(), "blank battle pointers are filled in");
   sram = (unsigned char*)retro_get_memory_data(RETRO_MEMORY_SAVE_RAM);
   memset(sram, 0, 0x2000);
   run(2);
   check(sram_blank(), "battle pointers are filled in only once");
   size   = retro_serialize_size();
   blank  = (unsigned char*)malloc(size);
   seeded = (unsigned char*)malloc(size);
   retro_serialize(blank, size);
   stop_linked();

   start_linked(1);
   sram       = (unsigned char*)retro_get_memory_data(RETRO_MEMORY_SAVE_RAM);
   sram[0x3E] = 0x12;
   run(1);
   check(sram[0x3C] == 0 && sram[0x3D] == 0 && sram[0x3E] == 0x12 && sram[0x3F] == 0,
         "battle pointers of a used save are kept");
   stop_linked();

   start_linked(1);
   retro_unserialize(blank, size);
   run(1);
   check(sram_blank(), "a loaded state is left as it is");
   stop_linked();

   start_linked(1);
   retro_serialize(seeded, size);
   stop_linked();
   start_linked(1);
   retro_unserialize(seeded, size);
   run(1);
   check(sram_seeded(), "a state from before the first frame has them");
   stop_linked();
   free(blank);
   free(seeded);

   start();
   run(1);
   check(sram_blank(), "SRAM is left alone without a link");
   stop();

   make_sram_rom(0xFD2F);
   start_linked(1);
   run(1);
   check(sram_blank(), "SRAM of other cartridges is left alone");
   stop_linked();
}

/* [addr] = in port */
static unsigned emit_store(unsigned pos, int port, int addr)
{
   rom[pos++] = 0xE4;
   rom[pos++] = (unsigned char)port;
   rom[pos++] = 0xA2;
   rom[pos++] = (unsigned char)addr;
   rom[pos++] = (unsigned char)(addr >> 8);
   return pos;
}

static unsigned emit_wait_line(unsigned pos, int line)
{
   pos        = emit(pos, "\xE4\x02\x3C", 3);
   rom[pos++] = (unsigned char)line;
   return emit(pos, "\x75\xFA", 2);
}

/* Runs the program that ends at pos and lends its RAM */
static const unsigned char *run_program(unsigned pos, int frames)
{
   emit(pos, "\xEB\xFE", 2);
   start();
   run(frames);
   return (const unsigned char*)retro_get_memory_data(RETRO_MEMORY_SYSTEM_RAM);
}

static void test_interrupts(void)
{
   const unsigned char *ram;
   unsigned pos = begin_program();

   pos = emit_out(pos, 0xB0, 0x0B);
   pos = emit_wait_line(pos, 1);
   pos = emit_out(pos, 0xB2, 0xC0); /* HBlank timer and VBlank */
   pos = emit_out(pos, 0xA4, 0x02);
   pos = emit_out(pos, 0xA5, 0x00);
   pos = emit_out(pos, 0xA2, 0x01);
   pos = emit_wait_line(pos, 100);
   pos = emit_store(pos, 0xB4, 0x1000);
   pos = emit_wait_line(pos, 150);
   pos = emit_out(pos, 0xB2, 0x00);
   pos = emit_store(pos, 0xB4, 0x1001);
   pos = emit_store(pos, 0xB0, 0x1002);
   pos = emit_out(pos, 0xB6, 0x80);
   pos = emit_store(pos, 0xB4, 0x1003);
   pos = emit_store(pos, 0xB0, 0x1004);
   ram = run_program(pos, 5);
   check(ram[0x1000] == 0x80, "HBlank timer raises its interrupt");
   check(ram[0x1001] == 0xC0, "interrupts stay latched when disabled");
   check(ram[0x1002] == 0x0F && ram[0x1004] == 0x0E, "highest interrupt goes first");
   check(ram[0x1003] == 0x40, "interrupts are acknowledged one by one");
   stop();

   pos = begin_program();
   pos = emit_out(pos, 0xB5, 0x40);
   pos = emit_out(pos, 0xB2, 0x02);
   /* [1000] = in B4; loop */
   pos = emit_store(pos, 0xB4, 0x1000);
   emit(pos, "\xEB\xF9", 2);
   start();
   run(3);
   ram = (const unsigned char*)retro_get_memory_data(RETRO_MEMORY_SYSTEM_RAM);
   check(!ram[0x1000], "no key interrupt without a key");
   hold_a = 1;
   run(3);
   hold_a = 0;
   check(ram[0x1000] == 0x02, "a key press raises its interrupt");
   stop();
}

/* A pitch sweep sounds the same, whether or not sound ports are written */
static void test_sweep(void)
{
   output_t idle;
   int busy;

   audio_limit = 20000;
   for (busy = 0; busy < 2; busy++)
   {
      unsigned i;
      unsigned pos = begin_program();

      for (i = 0; i < 8; i++) /* [1020 + i] = FF */
      {
         pos        = emit(pos, "\xC6\x06", 2);
         rom[pos++] = (unsigned char)(0x20 + i);
         pos        = emit(pos, "\x10\xFF", 2);
      }
      pos = emit_out(pos, 0x8F, 0x40);
      pos = emit_out(pos, 0x85, 0x04);
      pos = emit_out(pos, 0x8A, 0xFF);
      pos = emit_out(pos, 0x8C, 0x05);
      pos = emit_out(pos, 0x8D, 0x00);
      pos = emit_out(pos, 0x91, 0x09);
      pos = emit_out(pos, 0x90, 0x44);
      if (busy)
         pos = emit(pos, "\xE6\x9E\xEB\xFC", 4);
      run_program(pos, 30);
      stop();
      if (!busy)
         idle = out;
   }
   audio_limit = 0;
   check(out.peak[0] > 100 && out.audio_frames > 20000 && idle.audio_frames > 20000
         && out.audio_hash == idle.audio_hash, "pitch sweeps by its own clock");
}

/* The vblank handler shows whether A is held as the color of the screen */
static void test_input_lag(void)
{
   unsigned pos = begin_program();
   int linked;

   pos = emit(pos, "\xC7\x06\x18\x01\x00\x04", 6);        /* vector 46: F000:0400 */
   pos = emit(pos, "\xC7\x06\x1A\x01\x00\xF0", 6);
   pos = emit_out(pos, 0x1C, 0xF0);
   pos = emit_out(pos, 0xB0, 0x40);
   pos = emit_out(pos, 0xB2, 0x40);
   pos = emit_out(pos, 0xB5, 0x40);
   pos = emit(pos, "\xBC\x00\x20", 3);                    /* sp = 2000 */
   emit(pos, "\xFB\xF4\xEB\xFD", 4);                      /* sti; hlt; jmp */
   /* in al, B5; shr al, 2; and al, 1; out 01, al; al = 40; out B6, al; iret */
   emit(0x400, "\xE4\xB5\xC0\xE8\x02\x24\x01\xE6\x01\xB0\x40\xE6\xB6\xCF", 14);

   for (linked = 0; linked < 2; linked++)
   {
      unsigned short before;

      if (linked)
         start_linked(1);
      else
         start();
      run(5);
      before = screen[0];
      hold_a = 1;
      run(1);
      hold_a = 0;
      check(screen[0] != before && screen[224 * 144 - 1] == screen[0], linked
            ? "a key press shows in the same frame while linked"
            : "a key press shows in the same frame");
      if (linked)
         stop_linked();
      else
         stop();
   }
}

/* With the line count changing all the time, frames do not end with the
 * retro_run, but a lent framebuffer does */
static void test_linked_video(void)
{
   output_t own;
   int portrait;

   make_rom(1);
   for (portrait = 0; portrait < 2; portrait++)
   {
      opt_rotate = portrait ? "portrait" : "landscape";
      start_linked(1);
      run(60);
      own = out;
      stop_linked();
      lend = 1;
      start_linked(1);
      run(60);
      stop_linked();
      lend = 0;
      check(out.lent_frames > 0 && own.video_hash == out.video_hash, portrait
            ? "lent portrait framebuffer gets the same picture while linked"
            : "lent framebuffer gets the same picture while linked");
   }
   opt_rotate = "landscape";
}

/* Sets the clock to a second before a leap day, with an alarm at midnight */
static void test_rtc(void)
{
   static const unsigned char before[7] = { 0x24, 0x02, 0x28, 0x03, 0x23, 0x59, 0x59 };
   static const unsigned char after[7]  = { 0x24, 0x02, 0x29, 0x04, 0x00, 0x00, 0x00 };
   const unsigned char *ram;
   unsigned i, loop;
   unsigned pos = begin_program();

   pos = emit_store(pos, 0xCA, 0x1010);
   pos = emit_out(pos, 0xCA, 0x13);
   pos = emit_store(pos, 0xCB, 0x1011);
   pos = emit_out(pos, 0xCB, 0x60);         /* 24 hours, alarm on */
   pos = emit_out(pos, 0xCA, 0x12);
   pos = emit_out(pos, 0xCB, 0x00);
   pos = emit_out(pos, 0xCA, 0x18);
   pos = emit_out(pos, 0xCB, 0x00);
   pos = emit_out(pos, 0xB2, 0x04);
   pos = emit_out(pos, 0xCB, before[0]);
   pos = emit_out(pos, 0xCA, 0x14);
   for (i = 1; i < 7; i++)
      pos = emit_out(pos, 0xCB, before[i]);
   pos  = emit_store(pos, 0xB4, 0x1012);
   loop = pos;
   pos  = emit_out(pos, 0xCA, 0x15);
   for (i = 0; i < 7; i++)
      pos = emit_store(pos, 0xCB, 0x1000 + i);
   pos  = emit_store(pos, 0xCA, 0x1008);
   pos  = emit(pos, "\xE4\xCA\xA8\x10\x75\xFA", 6); /* until it is not busy */
   pos  = emit_store(pos, 0xCA, 0x1007);
   pos  = emit_store(pos, 0xB4, 0x1013);
   pos  = emit(pos, "\xE9", 1);
   loop = loop - (pos + 2);
   rom[pos++] = (unsigned char)loop;
   rom[pos++] = (unsigned char)(loop >> 8);

   ram = run_program(pos, 90);
   check(!memcmp(ram + 0x1000, after, 7), "the clock knows leap days");
   check(ram[0x1008] == 0x15, "the clock takes time to transfer a byte");
   check(ram[0x1007] == 0x05, "the clock has no more than seven bytes of time");
   check(ram[0x1011] == 0x40, "the clock counts 24 hours and has power");
   check(!ram[0x1012] && ram[0x1013] == 0x04, "the alarm raises its interrupt");
   stop();
}

/* 33 sprites on line 8, the last one the farthest to the right */
static void test_sprite_limit(void)
{
   int i, first;

   for (first = 0; first < 2; first++)
   {
      unsigned pos = begin_program();

      for (i = 0; i < 33; i++) /* 0800: tile 1, y = 8, x = 0 or 100 */
      {
         pos        = emit(pos, "\xC6\x06", 2);
         rom[pos++] = (unsigned char)(i * 4);
         pos        = emit(pos, "\x08\x01\xC7\x06", 4);
         rom[pos++] = (unsigned char)(i * 4 + 2);
         pos        = emit(pos, "\x08\x08", 2);
         rom[pos++] = (unsigned char)(i < 32 ? 0 : 100);
      }
      pos = emit(pos, "\xBF\x10\x20\xB9\x10\x00\xB0\xFF\xF3\xAA", 10); /* tile 1 = FF */
      pos = emit_out(pos, 0x1C, 0xF0);
      pos = emit_out(pos, 0x1D, 0x0F);
      pos = emit_out(pos, 0x31, 0x10);
      pos = emit_out(pos, 0x04, 0x04);
      pos = emit_out(pos, 0x05, first);
      pos = emit_out(pos, 0x06, 33 - first);
      pos = emit_out(pos, 0x00, 0x04);
      run_program(pos, 5);
      check((screen[8 * 224 + 100] != screen[0]) == first && screen[8 * 224] != screen[0], first
            ? "32 sprites on a line show" : "a 33rd sprite on a line does not");
      stop();
   }
}

/* The first line of a screen where the layer that window belongs to is solid,
 * with the corners of the window at ports from port on. Returns whether
 * column x shows the layer. */
static int window_shows(int sprites, int control, const unsigned char *window, int x)
{
   int i, shown;
   unsigned pos = begin_program();

   pos = emit(pos, "\xBF\x10\x20\xB9\x10\x00\xB0\xFF\xF3\xAA", 10); /* tile 1 = FF */
   if (sprites) /* 28 from 0800 on, all for the outside of the window */
      for (i = 0; i < 28; i++)
      {
         pos        = emit(pos, "\xC7\x06", 2);
         rom[pos++] = (unsigned char)(i * 4);
         pos        = emit(pos, "\x08\x01\x10\xC7\x06", 5);
         rom[pos++] = (unsigned char)(i * 4 + 2);
         pos        = emit(pos, "\x08\x00", 2);
         rom[pos++] = (unsigned char)(i * 8);
      }
   else /* di = 800, cx = 80, ax = 1, rep stosw: the first 32 lines */
      pos = emit(pos, "\xBF\x00\x08\xB9\x80\x00\xB8\x01\x00\xF3\xAB", 11);
   pos = emit_out(pos, 0x1C, 0xF0);
   pos = emit_out(pos, 0x1D, 0x0F);
   pos = emit_out(pos, 0x21, 0x10);
   pos = emit_out(pos, 0x31, 0x10);
   pos = emit_out(pos, 0x04, 0x04);
   pos = emit_out(pos, 0x06, 28);
   pos = emit_out(pos, 0x07, 0x10);
   for (i = 0; i < 4; i++)
      pos = emit_out(pos, (sprites ? 0x0C : 0x08) + i, window[i]);
   pos   = emit_out(pos, 0x00, control);
   run_program(pos, 5);
   shown = screen[x] != screen[100 * 224];
   stop();
   return shown;
}

static void test_windows(void)
{
   static const unsigned char window[4]  = { 50, 0, 99, 9 };
   static const unsigned char swapped[4] = { 99, 9, 50, 0 };
   int sprites;

   check(window_shows(0, 0x22, window, 50) && window_shows(0, 0x22, window, 99)
         && !window_shows(0, 0x22, window, 49) && !window_shows(0, 0x22, window, 100),
         "screen 2 shows inside its window");
   check(!window_shows(0, 0x22, swapped, 70) && !window_shows(0, 0x22, swapped, 10),
         "nothing is inside of a window with swapped corners");
   check(window_shows(0, 0x12, window, 10) && window_shows(0, 0x12, window, 70),
         "a window that is not enabled has no effect");
   for (sprites = 0; sprites < 2; sprites++)
   {
      int control = sprites ? 0x0C : 0x32;
      check(!window_shows(sprites, control, window, 50) && !window_shows(sprites, control, window, 99)
            && window_shows(sprites, control, window, 49) && window_shows(sprites, control, window, 100),
            sprites ? "sprites show outside of the window" : "screen 2 shows outside of its window");
      check(!window_shows(sprites, control, swapped, 70) && window_shows(sprites, control, swapped, 10),
            sprites ? "sprites do not show between swapped corners" : "screen 2 does not show between swapped corners");
   }
}

/* Writes the sprite table on line 143, and turns off the display or sound */
static void test_display_off(void)
{
   int i;

   for (i = 0; i < 2; i++)
   {
      unsigned pos = begin_program();

      pos = emit(pos, "\xBF\x10\x20\xB9\x10\x00\xB0\xFF\xF3\xAA", 10); /* tile 1 = FF */
      pos = emit_out(pos, 0x1C, 0xF0);
      pos = emit_out(pos, 0x1D, 0x0F);
      pos = emit_out(pos, 0x30, 0x00); /* tile 0 does not show */
      pos = emit_out(pos, 0x31, 0x10);
      pos = emit_out(pos, 0x04, 0x04);
      pos = emit_out(pos, 0x06, 1);
      pos = emit_out(pos, 0x14, i);
      pos = emit_out(pos, 0x91, i);
      pos = emit_out(pos, 0x00, 0x04);
      pos = emit_out(pos, 0x6A, 0x80);
      pos = emit_out(pos, 0x65, 0x40);
      pos = emit_wait_line(pos, 143);
      pos = emit(pos, "\xC7\x06\x00\x08\x01\x00", 6);
      pos = emit_wait_line(pos, 145);
      pos = emit(pos, "\xC7\x06\x00\x08\x00\x00", 6);
      emit(pos, "\xEB\xFE", 2);
      start();
      run(1); /* Two frames with the 60Hz option, the first one skipped */
      check((screen[0] != screen[100 * 224]) == i, i
            ? "the sprite table is copied on line 144" : "nothing shows with the display off");
      check((out.peak[0] > 1000) == i, i ? "sound plays when it is on" : "sound can be turned off");
      stop();
   }
}

/* Reads back what is played */
static void test_sound_output(void)
{
   const unsigned char *ram;
   unsigned i;
   unsigned pos = begin_program();

   for (i = 0; i < 16; i++) /* 1000 + i: samples 2 and 5 */
   {
      pos        = emit(pos, "\xC6\x06", 2);
      rom[pos++] = (unsigned char)i;
      pos        = emit(pos, "\x10\x52", 2);
   }
   pos = emit_out(pos, 0x8F, 0x40);
   pos = emit_out(pos, 0x88, 0x31);
   pos = emit_out(pos, 0x90, 0x01);
   pos = emit_store(pos, 0x96, 0x1100);
   pos = emit_store(pos, 0x98, 0x1101);
   pos = emit_store(pos, 0x9A, 0x1102);
   pos = emit(pos, "\xE4\x98\x3C\x0F\x75\xFA", 6); /* until the next step */
   pos = emit_out(pos, 0x90, 0x00);
   pos = emit_store(pos, 0x98, 0x1103);
   pos = emit_out(pos, 0x90, 0x01);
   pos = emit_store(pos, 0x98, 0x1104);
   ram = run_program(pos, 5);
   check(ram[0x1100] == 2 && ram[0x1101] == 6 && ram[0x1102] == 8, "sound output can be read");
   check(!ram[0x1103] && ram[0x1104] == 15, "a channel resumes where it stopped");
   stop();
}

static void test_ports(void)
{
   const unsigned char *ram;
   unsigned pos = begin_program();

   pos = emit_out(pos, 0x40, 0xFE);
   pos = emit_store(pos, 0x40, 0x1000);
   pos = emit_out(pos, 0x60, 0x80);
   pos = emit_out(pos, 0x40, 0xFE);
   pos = emit_store(pos, 0x40, 0x1001);
   /* 8000 bytes from 0 to 4000 */
   pos = emit_out(pos, 0x40, 0x00);
   pos = emit_out(pos, 0x41, 0x00);
   pos = emit_out(pos, 0x42, 0x00);
   pos = emit_out(pos, 0x44, 0x00);
   pos = emit_out(pos, 0x45, 0x40);
   pos = emit_out(pos, 0x46, 0x00);
   pos = emit_out(pos, 0x47, 0x80);
   pos = emit(pos, "\xC6\x06\x00\x00\x5A", 5);          /* [0] = 5A */
   pos = emit_wait_line(pos, 1);
   pos = emit_out(pos, 0x48, 0x80);
   pos = emit_store(pos, 0x02, 0x1002);
   ram = run_program(pos, 5);
   check(ram[0x1000] == 0x00 && ram[0x1001] == 0xFE, "DMA ports need color mode");
   check(ram[0x4000] == 0x5A, "DMA copies");
   check(ram[0x1002] == 1 + 0x8000 / 256, "the CPU waits for DMA");
   stop();

   pos = begin_program();
   pos = emit_out(pos, 0x60, 0x80);
   pos = emit_out(pos, 0x42, 0x0F);
   pos = emit_out(pos, 0x45, 0x40);
   pos = emit_out(pos, 0x46, 0x10);
   pos = emit_out(pos, 0xA0, 0x0C);
   pos = emit_out(pos, 0x48, 0x80);
   pos = emit_store(pos, 0x46, 0x1000);
   pos = emit_out(pos, 0xA0, 0x04);
   pos = emit_out(pos, 0x48, 0x80);
   pos = emit_store(pos, 0x46, 0x1001);
   ram = run_program(pos, 5);
   check(ram[0x1000] == 0x10 && !ram[0x1001], "DMA does not read slow ROM");
   stop();

   pos = begin_program();
   pos = emit_out(pos, 0x6A, 0x80);
   pos = emit_out(pos, 0x65, 0x40);
   run_program(pos, 5);
   check(out.peak[0] > 1000 && !out.peak[1], "Hyper Voice plays on the left alone");
   stop();

   pos = begin_program();
   pos = emit_out(pos, 0x6A, 0x80);
   pos = emit_out(pos, 0x69, 0x40);
   run_program(pos, 5);
   check(out.peak[0] > 1000 && !out.peak[1], "the first Hyper Voice sample goes to the left");
   stop();
}

/* [addr] = val */
static unsigned emit_poke(unsigned pos, int addr, int val)
{
   pos        = emit(pos, "\xC6\x06", 2);
   rom[pos++] = (unsigned char)addr;
   rom[pos++] = (unsigned char)(addr >> 8);
   rom[pos++] = (unsigned char)val;
   return pos;
}

/* es:[to] = [from] */
static unsigned emit_peek(unsigned pos, int from, int to)
{
   rom[pos++] = 0xA0;
   rom[pos++] = (unsigned char)from;
   rom[pos++] = (unsigned char)(from >> 8);
   pos        = emit(pos, "\x26\xA2", 2);
   rom[pos++] = (unsigned char)to;
   rom[pos++] = (unsigned char)(to >> 8);
   return pos;
}

static unsigned emit_flash_command(unsigned pos, int command)
{
   pos = emit_poke(pos, 0x0AAA, 0xAA);
   pos = emit_poke(pos, 0x0555, 0x55);
   return emit_poke(pos, 0x0AAA, command);
}

/* The start of a program at F000:0100 that copies itself to RAM and goes on
 * there, as it cannot run from ROM while that is switched */
static unsigned begin_ram_program(void)
{
   memset(rom, 0x90, ROM_SIZE);
   /* cld; cli; ax = es = ss = 0; ds = F000; si = di = 0; cx = 400; rep movsw;
    * ds = 0; jmp 0000:0200 */
   emit(0x100, "\xFC\xFA\x31\xC0\x8E\xC0\x8E\xD0\xB8\x00\xF0\x8E\xD8\x31\xF6\x31\xFF"
         "\xB9\x00\x04\xF3\xA5\x31\xC0\x8E\xD8\xEA\x00\x02\x00\x00", 31);
   return 0x200;
}

static void test_wonderwitch(void)
{
   static const unsigned char footer[16] = {
      0xEA, 0x00, 0x01, 0x00, 0xF0, 0x00, 0x43, 0x01,
      0xB7, 0x00, 0x02, 0x04, 0x04, 0x01, 0x6E, 0x6B
   };
   static unsigned char flash[0x80000];
   const unsigned char *ram, *save;
   unsigned i;
   unsigned pos = begin_ram_program();

   pos = emit_out(pos, 0xC1, 0x01);
   pos = emit(pos, "\xB8\x00\x10\x8E\xD8", 5);           /* ds = 1000 */
   pos = emit_poke(pos, 0x0010, 0x77);                    /* SRAM */
   pos = emit_out(pos, 0xCE, 0x01);
   pos = emit_flash_command(pos, 0x80);
   pos = emit_flash_command(pos, 0x00);                   /* not an erase command */
   pos = emit_peek(pos, 0x0010, 0x1000);
   pos = emit_flash_command(pos, 0x80);
   pos = emit_poke(pos, 0x0AAA, 0xAA);
   pos = emit_poke(pos, 0x0555, 0x55);
   pos = emit_poke(pos, 0x0000, 0x30);                    /* erase 10000-1FFFF */
   pos = emit_flash_command(pos, 0xA0);
   pos = emit_poke(pos, 0x0010, 0x5A);
   pos = emit_flash_command(pos, 0xA0);
   pos = emit_poke(pos, 0x0010, 0x0F);
   pos = emit_poke(pos, 0x0011, 0x00);                    /* not a command */
   pos = emit_flash_command(pos, 0x90);
   pos = emit_peek(pos, 0x0000, 0x1001);
   pos = emit_peek(pos, 0x0002, 0x1002);
   pos = emit(pos, "\xB8\x00\x20\x8E\xD8", 5);           /* ds = 2000 */
   pos = emit_peek(pos, 0x0003, 0x1003);
   pos = emit(pos, "\xB8\x00\x10\x8E\xD8", 5);
   pos = emit_poke(pos, 0x0000, 0xF0);
   pos = emit_flash_command(pos, 0x20);
   pos = emit_poke(pos, 0x0000, 0xA0);
   pos = emit_poke(pos, 0x0020, 0x33);
   pos = emit_poke(pos, 0x0000, 0xA0);
   pos = emit_poke(pos, 0x0021, 0x44);
   pos = emit_poke(pos, 0x0000, 0x90);
   pos = emit_poke(pos, 0x0000, 0xF0);
   pos = emit_peek(pos, 0x0021, 0x1004);
   pos = emit_out(pos, 0xC1, 0x07);
   pos = emit_flash_command(pos, 0x80);
   pos = emit_poke(pos, 0x0AAA, 0xAA);
   pos = emit_poke(pos, 0x0555, 0x55);
   pos = emit_poke(pos, 0x3000, 0x30);                    /* erase 72000-73FFF */
   pos = emit_out(pos, 0xC1, 0x01);
   pos = emit_out(pos, 0xCE, 0x00);
   pos = emit_peek(pos, 0x0010, 0x1005);
   emit(pos, "\xEB\xFE", 2);

   memset(flash, 0x5F, sizeof(flash));
   memcpy(flash + 0x70000, rom, ROM_SIZE);
   memset(flash + 0x71000, 0x5F, 0xF000);
   memcpy(flash + 0x70000, "ELISA", 5);
   memcpy(flash + sizeof(flash) - 16, footer, 16);
   image      = flash;
   image_size = sizeof(flash);
   start();
   run(5);
   ram  = (const unsigned char*)retro_get_memory_data(RETRO_MEMORY_SYSTEM_RAM);
   save = (const unsigned char*)retro_get_memory_data(RETRO_MEMORY_SAVE_RAM) + 0x40000;
   check(retro_get_memory_size(RETRO_MEMORY_SAVE_RAM) == 0x40000 + 0x80000, "WonderWitch saves its flash");
   check(ram[0x1000] == 0x5F && ram[0x1005] == 0x77, "port CE selects SRAM or flash");
   check(ram[0x1001] == 0x04 && ram[0x1002] == 0x0C && ram[0x1003] == 0x22, "flash tells its type");
   check(save[0x0FFFF] == 0x5F && save[0x10000] == 0xFF && save[0x1FFFF] == 0xFF && save[0x20000] == 0x5F,
         "flash is erased by the sector");
   for (i = 0x71FFF; i < 0x74002 && save[i] == (i < 0x72000 || i >= 0x74000 ? 0x5F : 0xFF); i++);
   check(i == 0x74002, "the last sectors of flash are smaller");
   check(save[0x10010] == 0x0A && save[0x10011] == 0xFF, "programming flash clears bits");
   check(save[0x10020] == 0x33 && save[0x10021] == 0x44 && ram[0x1004] == 0x44, "flash can be programmed fast");
   stop();
   image      = rom;
   image_size = sizeof(rom);
}

/* 32MB, of which the lower half is out of reach without the Bandai 2003 */
static void test_mapper(void)
{
   const size_t size    = 0x2000000;
   unsigned char *large = (unsigned char*)calloc(1, size);
   unsigned char *end   = large + size;
   const unsigned char *ram;
   int mapper;
   unsigned pos = begin_ram_program();

   pos = emit_out(pos, 0xD2, 0x05);
   pos = emit_out(pos, 0xD3, 0x00);
   pos = emit_out(pos, 0xC3, 0x05);
   pos = emit_out(pos, 0xCF, 0x10);
   pos = emit(pos, "\xB8\x00\x20\x8E\xD8", 5);           /* ds = 2000 */
   pos = emit_peek(pos, 0, 0x1000);
   pos = emit(pos, "\xB8\x00\x30\x8E\xD8", 5);
   pos = emit_peek(pos, 0, 0x1001);
   pos = emit(pos, "\xB8\x00\x40\x8E\xD8", 5);
   pos = emit_peek(pos, 0, 0x1002);
   emit(pos, "\xEB\xFE", 2);

   memcpy(end - ROM_SIZE, rom, ROM_SIZE);
   memset(end - 16, 0, 16);
   memcpy(end - 16, "\xEA\x00\x01\x00\xF0", 5);
   large[0x005 << 16] = 0x11;
   large[0x105 << 16] = 0x22;
   large[0x104 << 16] = 0x33;
   image      = large;
   image_size = size;
   for (mapper = 1; mapper >= 0; mapper--)
   {
      end[-3] = (unsigned char)mapper;
      start();
      run(5);
      ram = (const unsigned char*)retro_get_memory_data(RETRO_MEMORY_SYSTEM_RAM);
      if (mapper)
         check(ram[0x1000] == 0x11 && ram[0x1001] == 0x22 && ram[0x1002] == 0x33, "ROM above 16MB is within reach");
      else
         check(ram[0x1000] != 0x11 && ram[0x1002] != 0x33, "the Bandai 2001 has no more bank registers");
      stop();
   }
   image      = rom;
   image_size = sizeof(rom);
   free(large);
}

static void test_clock_save(void)
{
   static const unsigned char before[8] = { 0x24, 0x02, 0x28, 0x03, 0x23, 0x59, 0x58, 0x40 };
   static const unsigned char after[7]  = { 0x24, 0x02, 0x29, 0x04, 0x00, 0x00, 0x03 };
   unsigned char now[18], *save;
   unsigned long stamp;
   int i;

   emit(begin_program(), "\xEB\xFE", 2);
   start();
   check(retro_get_memory_size(RETRO_MEMORY_RTC) == 0, "cartridges without a clock do not save one");
   stop();

   rom[ROM_SIZE - 3] = 0x01;
   start();
   save  = (unsigned char*)retro_get_memory_data(RETRO_MEMORY_RTC);
   check(retro_get_memory_size(RETRO_MEMORY_RTC) == 18, "the clock can be saved");
   memcpy(now, save, 18);
   stamp = save[8] | (save[9] << 8) | ((unsigned long)save[10] << 16) | ((unsigned long)save[11] << 24);
   stamp -= 5;
   memcpy(save, before, 8);
   for (i = 0; i < 4; i++)
      save[8 + i] = (unsigned char)(stamp >> (i * 8));
   run(1);
   check(!memcmp(save, after, 7) && !memcmp(save + 8, now + 8, 8), "the clock goes on while the console is off");
   stop();

   start();
   save = (unsigned char*)retro_get_memory_data(RETRO_MEMORY_RTC);
   memcpy(now, save, 18);
   memset(save, 0xFF, 18);
   run(1);
   check(!memcmp(save, now, 18), "a clock save that makes no sense is ignored");
   stop();
}

int main(void)
{
   make_rom(0);
   test_states();
   test_audio();
   test_video();
   test_tile_cache();
   test_eeprom();
   test_rom_image();
   test_cheats();
   test_interrupts();
   test_ports();
   test_rtc();
   test_sprite_limit();
   test_windows();
   test_display_off();
   test_sound_output();
   test_sweep();
   test_input_lag();
   test_linked_video();
   test_link();
   test_sram_seed();
   test_wonderwitch();
   test_mapper();
   test_clock_save();
   printf("%d failure(s)\n", failures);
   return failures != 0;
}
