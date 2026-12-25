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

#include <string.h>
#include <stdlib.h>

#include "wswan.h"
#include "sound.h"
#include "v30mz.h"
#include "wswan-memory.h"
#include "../state_inline.h"

#include "../include/blip/Blip_Buffer.h"

static Blip_Synth WaveSynth;

static Blip_Buffer sbuf[2];

static uint16 period[4];
static uint8 volume[4]; /* left volume in upper 4 bits, right in lower 4 bits */
static uint8 voice_volume;

static uint8 sweep_step, sweep_value;
static uint8 noise_control;
static uint8 control;
static uint8 output_control;
static uint8 sound_test;    /* Port 0x95: only bit 1, which speeds the sweep up */
static uint8 master_volume; /* Port 0x9E, only kept */

static int32 sweep_8192_divider;
static uint8 sweep_counter;
uint8 SampleRAMPos;

static int32 sample_cache[4][2];

/* Hyper Voice: samples written by sound DMA or the CPU become the output of
 * the two sides at the rate of its own clock */
static uint8 HyperVoice[2];    /* Written last, left and right */
static uint8 HVoiceChanged;    /* Bits 0 and 1: which of them is new */
static uint8 HVoiceNext;       /* The side that alternating writes go to */
static uint8 HVoiceClock;
static int16 HVoiceOutput[2];
static int32 last_hv_val[2];
static uint8 HVoiceCtrl, HVoiceChanCtrl;

static int32 period_counter[4];
static int32 last_val[4][2]; /* Last outputted value, l&r */
static uint8 sample_pos[4];
static uint16 nreg;
static uint32 last_ts;

static Blip_Buffer_state BlipState[2];
static uint8 BlipValid;

/* Forget the DAC output levels; used whenever the Blip integrator
 * has been reset to zero so that the next synth events re-acquire
 * absolute levels instead of leaving a permanent DC offset. */
static void ResetDACLevels(void)
{
   memset(sample_cache, 0, sizeof(sample_cache));
   memset(last_val, 0, sizeof(last_val));
   memset(last_hv_val, 0, sizeof(last_hv_val));
}


#define MK_SAMPLE_CACHE	\
   {    \
    int sample = (((wsRAM[((SampleRAMPos << 6) + (sample_pos[ch] >> 1) + (ch << 4)) ] >> ((sample_pos[ch] & 1) ? 4 : 0)) & 0x0F));    \
    sample_cache[ch][0] = sample * ((volume[ch] >> 4) & 0x0F);        \
    sample_cache[ch][1] = sample * ((volume[ch] >> 0) & 0x0F);        \
   }

#define MK_SAMPLE_CACHE_NOISE	\
   {    \
    int sample = ((nreg & 1) ? 0xF : 0x0);	\
    sample_cache[ch][0] = sample * ((volume[ch] >> 4) & 0x0F);        \
    sample_cache[ch][1] = sample * ((volume[ch] >> 0) & 0x0F);        \
   }

#define MK_SAMPLE_CACHE_VOICE \
   {    \
    int sample = volume[ch]; \
    int half = sample >> 1; \
    sample_cache[ch][0] = (voice_volume & 4) ? sample : (voice_volume & 8) ? half : 0; \
    sample_cache[ch][1] = (voice_volume & 1) ? sample : (voice_volume & 2) ? half : 0; \
   }

/* All bits set if either the speaker or the headphones are on */
#define AUDIBLE ((output_control & 0x09) ? ~(int32)0 : 0)

/* Most steps through a waveform repeat the previous level */
#define SYNCSAMPLE(wt)	\
   {	\
    int32 left = sample_cache[ch][0] & audible, right = sample_cache[ch][1] & audible;	\
    if(left != last_val[ch][0])	\
       Blip_Synth_offset(&WaveSynth, wt, left - last_val[ch][0], &sbuf[0]);	\
    if(right != last_val[ch][1])	\
       Blip_Synth_offset(&WaveSynth, wt, right - last_val[ch][1], &sbuf[1]);	\
    last_val[ch][0] = left;	\
    last_val[ch][1] = right;	\
   }

/* The step in progress began before, so what is left of it changes as well. A
 * counter that is past the new end goes all the way around. */
static void SetPeriod(unsigned ch, unsigned value)
{
   int32 elapsed = (2048 - period[ch]) - period_counter[ch];

   period[ch]         = value & 0x7FF;
   period_counter[ch] = (((2048 - period[ch]) - elapsed - 1) & 0x7FF) + 1;
}

void WSwan_SoundUpdate(void)
{
   unsigned int ch;
   const int32 audible = AUDIBLE;
   uint32 now     = v30mz_system_time;
   int32 run_time = now - last_ts;

   /* A stall began past the cycles handed out */
   if(run_time < 0)
   {
      now      = last_ts;
      run_time = 0;
   }

   for(ch = 0; ch < 4; ch++)
   {
      bool voice = ch == 1 && (control & 0x20); /* Direct D/A mode? */

      /* Channel is disabled? The voice plays regardless. */
      if(!(control & (1 << ch)) && !voice)
      {
         sample_cache[ch][0] = sample_cache[ch][1] = 0;
         SYNCSAMPLE(now);
         continue;
      }

      if(voice)
      {
         uint32 tmp_pt = 2048 - period[ch];

         /* The waveform goes on unheard */
         if((control & 0x02) && tmp_pt > 4)
         {
            period_counter[ch] -= run_time;
            while(period_counter[ch] <= 0)
            {
               sample_pos[ch]      = (sample_pos[ch] + 1) & 0x1F;
               period_counter[ch] += tmp_pt;
            }
         }

         MK_SAMPLE_CACHE_VOICE;
         SYNCSAMPLE(now);
      }
      else if(ch == 2 && (control & 0x40) && sweep_value) /* Sweep */
      {
         uint32 meow_timestamp = now - run_time;
         uint32 tmp_run_time   = run_time;

         while(tmp_run_time)
         {
            uint32 tmp_pt      = 2048 - period[ch];
            int32 sub_run_time = tmp_run_time;
            bool sweep         = false;

            if(sound_test & 0x02)
               sweep_8192_divider = 1;
            if(sub_run_time > sweep_8192_divider)
               sub_run_time = sweep_8192_divider;

            sweep_8192_divider -= sub_run_time;
            if(sweep_8192_divider <= 0)
            {
               sweep_8192_divider += 8192;
               sweep_counter--;
               if(sweep_counter <= 0)
               {
                  sweep_counter = sweep_step + 1;
                  sweep = true;
               }
            }

            meow_timestamp += sub_run_time;
            if(tmp_pt > 4)
            {
               period_counter[ch] -= sub_run_time;
               while(period_counter[ch] <= 0)
               {
                  sample_pos[ch] = (sample_pos[ch] + 1) & 0x1F;

                  MK_SAMPLE_CACHE;
                  SYNCSAMPLE(meow_timestamp + period_counter[ch]);
                  period_counter[ch] += tmp_pt;
               }
            }
            if(sweep)
               SetPeriod(ch, period[ch] + (int8)sweep_value);
            tmp_run_time -= sub_run_time;
         }
      }
      else if(ch == 3 && (control & 0x80)) /* Noise */
      {
         uint32 tmp_pt = 2048 - period[ch];

         period_counter[ch] -= run_time;
         while(period_counter[ch] <= 0)
         {
            static const uint8 stab[8] = { 14, 10, 13, 4, 8, 6, 9, 11 };

            sample_pos[ch] = (sample_pos[ch] + 1) & 0x1F;

            /* Without, the output stays as it is */
            if(noise_control & 0x10)
               nreg = ((nreg << 1) | ((1 ^ (nreg >> 7) ^ (nreg >> stab[noise_control & 0x7])) & 1)) & 0x7FFF;

            MK_SAMPLE_CACHE_NOISE;
            SYNCSAMPLE(now + period_counter[ch]);
            period_counter[ch] += tmp_pt;
         }
      }
      else
      {
         uint32 tmp_pt = 2048 - period[ch];

         if(tmp_pt > 4)
         {
            period_counter[ch] -= run_time;
            while(period_counter[ch] <= 0)
            {
               sample_pos[ch] = (sample_pos[ch] + 1) & 0x1F;

               MK_SAMPLE_CACHE;
               SYNCSAMPLE(now + period_counter[ch]);
               period_counter[ch] += tmp_pt;
            }
         }
      }
   }

   {
      /* In 11 bits */
      int32 left  = (HVoiceCtrl & 0x80) ? (HVoiceOutput[0] >> 5) & audible : 0;
      int32 right = (HVoiceCtrl & 0x80) ? (HVoiceOutput[1] >> 5) & audible : 0;

      if(left != last_hv_val[0])
         Blip_Synth_offset(&WaveSynth, now, left - last_hv_val[0], &sbuf[0]);
      if(right != last_hv_val[1])
         Blip_Synth_offset(&WaveSynth, now, right - last_hv_val[1], &sbuf[1]);
      last_hv_val[0] = left;
      last_hv_val[1] = right;
   }
   last_ts = now;
}

/* Volumes and the like do not wait for the next step */
static void UpdateLevels(void)
{
   const int32 audible = AUDIBLE;
   unsigned ch;

   for(ch = 0; ch < 4; ch++)
   {
      if(!(control & (1 << ch)) || (ch == 1 && (control & 0x20)))
         continue;

      if(ch == 3 && (control & 0x80))
      {
         MK_SAMPLE_CACHE_NOISE;
      }
      else
      {
         MK_SAMPLE_CACHE;
      }
      SYNCSAMPLE(last_ts);
   }
}

static void HyperVoiceWrite(unsigned side, uint8 V)
{
   HyperVoice[side]  = V;
   HVoiceChanged    |= 1 << side;
}

/* A sample written by the CPU goes to the two sides in turns */
static void HyperVoiceAlternate(uint8 V)
{
   HyperVoiceWrite(HVoiceNext, V);
   HVoiceNext ^= 1;
}

void WSwan_HyperVoiceDMA(uint8 V)
{
   switch(HVoiceChanCtrl & 0x60)
   {
      case 0x00: HyperVoiceAlternate(V); break;
      case 0x20: HyperVoiceWrite(0, V); HVoiceNext = 0; break;
      case 0x40: HyperVoiceWrite(1, V); HVoiceNext = 1; break;
      case 0x60:
         HyperVoiceWrite(0, V);
         HyperVoiceWrite(1, V);
         HVoiceNext = 1;
         break;
   }
}

static int16 HyperVoiceScale(uint8 V)
{
   unsigned shift = 8 - (HVoiceCtrl & 3);

   switch(HVoiceCtrl & 0xC)
   {
      case 0x0: return (int16)(uint16)(V << shift);
      case 0x4: return (int16)(uint16)((V | 0xFF00) << shift);
      case 0x8: return (int16)(uint16)((uint32)(int32)(int8)V << shift);
      default:  return (int16)(uint16)(V << 8);
   }
}

void WSwan_HyperVoiceTick(void)
{
   static const uint8 divider[8] = { 1, 2, 3, 4, 5, 6, 8, 12 };

   if(!(HVoiceCtrl & 0x80) || ++HVoiceClock < divider[(HVoiceCtrl >> 4) & 7])
      return;

   HVoiceClock = 0;
   if(HVoiceChanged)
   {
      if(HVoiceChanged & 1)
         HVoiceOutput[0] = HyperVoiceScale(HyperVoice[0]);
      if(HVoiceChanged & 2)
         HVoiceOutput[1] = HyperVoiceScale(HyperVoice[1]);
      HVoiceChanged = 0;
      WSwan_SoundUpdate();
   }
}

void WSwan_SoundWrite(uint32 A, uint8 V)
{
   WSwan_SoundUpdate();

   if(A >= 0x80 && A <= 0x87)
   {
      int ch = (A - 0x80) >> 1;

      if(A & 1)
         SetPeriod(ch, (period[ch] & 0x00FF) | ((V & 0x07) << 8));
      else
         SetPeriod(ch, (period[ch] & 0x0700) | V);
   }
   else if(A >= 0x88 && A <= 0x8B)
      volume[A - 0x88] = V;
   else if(A == 0x8C)
      sweep_value = V;
   else if(A == 0x8D)
   {
      sweep_step = V & 0x1F;
      sweep_counter = sweep_step + 1;
      sweep_8192_divider = 8192;
   }
   else if(A == 0x8E)
   {
      if(V & 0x8)
         nreg = 0;

      noise_control = V & 0x17;
   }
   else if(A == 0x90)
      control = V & 0xEF; /* Channels resume where they were stopped */
   else if(A == 0x91)
      output_control = V & 0xF;
   else if(A == 0x94)
      voice_volume = V & 0xF;
   else switch(A)
   {
      case 0x6A: HVoiceCtrl = V; break;
      case 0x6B: HVoiceChanCtrl = V & 0x6F; break;
      case 0x8F:
         if(V != SampleRAMPos)
         {
            SampleRAMPos = V;
            WSwan_UpdateWriteMap();
         }
         break;
      case 0x95: sound_test = V; break;
      case 0x9E: master_volume = V & 0x03; break;
      case 0x64:
      case 0x65:
      case 0x66:
      case 0x67:
      {
         int16 *out = &HVoiceOutput[(A >> 1) & 1];
         *out = (int16)((A & 1) ? ((*out & 0x00FF) | (V << 8)) : ((*out & 0xFF00) | V));
         break;
      }
      case 0x69: HyperVoiceAlternate(V); break;
   }
   WSwan_SoundUpdate();

   if((A >= 0x88 && A <= 0x8B) || (A >= 0x8E && A <= 0x91))
      UpdateLevels();
}

uint8 WSwan_SoundRead(uint32 A)
{
   WSwan_SoundUpdate();

   if(A >= 0x80 && A <= 0x87)
   {
      int ch = (A - 0x80) >> 1;

      if(A & 1)
         return(period[ch] >> 8);
      return(period[ch]);
   }
   else if(A >= 0x88 && A <= 0x8B)
      return(volume[A - 0x88]);
   else switch(A)
   {
      case 0x6A: return(HVoiceCtrl);
      case 0x6B: return(HVoiceChanCtrl);
      case 0x8C: return(sweep_value);
      case 0x8D: return(sweep_step);
      case 0x8E: return(noise_control);
      case 0x8F: return(SampleRAMPos);
      case 0x90: return(control);
      case 0x91: return(output_control | 0x80);
      case 0x92: return((nreg >> 0) & 0xFF);
      case 0x93: return((nreg >> 8) & 0xFF);
      case 0x94: return(voice_volume);
      case 0x95: return(sound_test);
      /* What the channels add up to: right, left, and both */
      case 0x96:
      case 0x97:
      case 0x98:
      case 0x99:
      case 0x9A:
      case 0x9B:
      {
         unsigned ch, sum = 0;

         for(ch = 0; ch < 4; ch++)
         {
            if(A >= 0x98)
               sum += sample_cache[ch][0];
            if(A < 0x98 || A >= 0x9A)
               sum += sample_cache[ch][1];
         }
         return((sum >> ((A & 1) * 8)) & 0xFF);
      }
      case 0x9E: return(master_volume);
      default:
         break;
   }

   return 0;
}

int32 WSwan_SoundFlush(int16 *SoundBuf, int32 MaxFrames)
{
   int32 FrameCount;

   WSwan_SoundUpdate();

   Blip_Buffer_end_frame(&sbuf[0], last_ts);
   Blip_Buffer_end_frame(&sbuf[1], last_ts);

   FrameCount = Blip_Buffer_read_samples(&sbuf[0], SoundBuf    , MaxFrames);
   FrameCount = Blip_Buffer_read_samples(&sbuf[1], SoundBuf + 1, MaxFrames);

   last_ts = 0;

   return(FrameCount);
}

static void RedoVolume(void)
{
   /* effective volume 1/4 */
   Blip_Synth_set_volume_n(&WaveSynth, 1, 4, 256);
}

void WSwan_SoundInit(void)
{
   unsigned i;
   for(i = 0; i < 2; i++)
   {
      Blip_Buffer_init(&sbuf[i]);
      Blip_Buffer_set_sample_rate(&sbuf[i], 44100, 60);
      Blip_Buffer_set_clock_rate(&sbuf[i], (long)(3072000));
      Blip_Buffer_bass_freq(&sbuf[i], 20);
   }

   RedoVolume();
}

bool WSwan_SetSoundRate(uint32 rate)
{
   unsigned i;
   for(i = 0; i < 2; i++)
      Blip_Buffer_set_sample_rate(&sbuf[i], rate ? rate : 44100, 60);

   /* set_sample_rate cleared the buffers, zeroing the Blip
    * integrators; drop the tracked DAC levels with them or every
    * channel keeps a permanent DC offset until it next changes
    * amplitude. */
   ResetDACLevels();

   return(true);
}

int WSwan_SoundStateAction(StateMem *sm, int load, int data_only)
{
   int ok;
   SFORMAT StateRegs[] =
   {
      SFARRAY16(period, 4),
      SFARRAY(volume, 4),
      SFVAR(voice_volume),
      SFVAR(sweep_step),
      SFVAR(sweep_value),
      SFVAR(noise_control),
      SFVAR(control),
      SFVAR(output_control),
      SFVAR(HVoiceCtrl),
      SFVAR(HVoiceChanCtrl),

      SFVAR(sweep_8192_divider),
      SFVAR(sweep_counter),
      SFVAR(SampleRAMPos),
      SFARRAY32(period_counter, 4),
      SFARRAY(sample_pos, 4),
      SFVAR(nreg),

      /* Output-side DAC and resampler state. Not serialized
       * upstream, but without it audio is not sample-exact across
       * a savestate load: Blip_Buffer integrates deltas against
       * these levels, so a mismatch at load time turns into a
       * persistent DC offset on the reconstructed waveform.
       * Older savestates simply lack the fields (BlipValid stays
       * 0) and take the fallback path below. */
      SFARRAY32N(&sample_cache[0][0], 8, "sample_cache"),
      SFARRAY32N(&last_val[0][0], 8, "last_val"),
      SFARRAY32N(last_hv_val, 2, "last_hv_val"),
      SFVARN(HyperVoice[0], "HyperVoice"),
      SFVARN(HyperVoice[1], "HyperVoiceR"),
      SFVAR(HVoiceChanged),
      SFVAR(HVoiceNext),
      SFVAR(HVoiceClock),
      SFARRAY16(HVoiceOutput, 2),
      SFVAR(sound_test),
      SFVAR(master_volume),
      SFVARN(BlipState[0].offset, "Blip0.offset"),
      SFVARN(BlipState[0].reader_accum, "Blip0.accum"),
      SFVARN(BlipState[0].sample_rate, "Blip0.rate"),
      SFVARN(BlipState[0].clock_rate, "Blip0.clock"),
      SFARRAY32N(BlipState[0].tail, BLIP_STATE_TAIL_COUNT, "Blip0.tail"),
      SFVARN(BlipState[1].offset, "Blip1.offset"),
      SFVARN(BlipState[1].reader_accum, "Blip1.accum"),
      SFVARN(BlipState[1].sample_rate, "Blip1.rate"),
      SFVARN(BlipState[1].clock_rate, "Blip1.clock"),
      SFARRAY32N(BlipState[1].tail, BLIP_STATE_TAIL_COUNT, "Blip1.tail"),
      SFVARN(BlipValid, "BlipValid"),
      SFEND
   };

   if(!load)
   {
      Blip_Buffer_save_state(&sbuf[0], &BlipState[0]);
      Blip_Buffer_save_state(&sbuf[1], &BlipState[1]);
      BlipValid = 1;
   }
   else
   {
      BlipValid = 0;

      /* Missing from older states */
      HVoiceChanged   = 0;
      HVoiceNext      = 0;
      HVoiceClock     = 0;
      HVoiceOutput[0] = HVoiceOutput[1] = 0;
      sound_test      = 0;
      master_volume   = 3;
   }

   ok = MDFNSS_StateAction(sm, load, data_only, StateRegs, "PSG", false);

   if(load)
      WSwan_UpdateWriteMap();

   if(!ok)
      return 0;

   if(load)
   {
      unsigned ch;
      int blip_ok = 0;

      if(BlipValid)
      {
         blip_ok  = Blip_Buffer_load_state(&sbuf[0], &BlipState[0]);
         blip_ok &= Blip_Buffer_load_state(&sbuf[1], &BlipState[1]);
      }
      else
      {
         Blip_Buffer_clear(&sbuf[0], 1);
         Blip_Buffer_clear(&sbuf[1], 1);
      }

      /* If the resampler state could not be restored (old
       * savestate, or the output rate changed between sessions),
       * its integrator is now zero; drop the DAC levels with it
       * so the two stay consistent. */
      if(!blip_ok)
         ResetDACLevels();

      HVoiceNext &= 1;

      if(sweep_8192_divider < 1)
         sweep_8192_divider = 1;

      for(ch = 0; ch < 4; ch++)
      {
         period[ch] &= 0x7FF;

         if(period_counter[ch] < 1)
            period_counter[ch] = 1;

         sample_pos[ch] &= 0x1F;
      }
   }

   return 1;
}

void WSwan_SoundReset(void)
{
   unsigned y,ch;

   memset(period, 0, sizeof(period));
   memset(volume, 0, sizeof(volume));
   voice_volume = 0;
   sweep_step = 0;
   sweep_value = 0;
   noise_control = 0;
   control = 0;
   output_control = 0;

   sweep_8192_divider = 8192;
   sweep_counter = 0;
   SampleRAMPos = 0;
   WSwan_UpdateWriteMap();

   for(ch = 0; ch < 4; ch++)
      period_counter[ch] = 2048;

   memset(sample_pos, 0, sizeof(sample_pos));
   nreg = 0;

   memset(sample_cache, 0, sizeof(sample_cache));
   memset(last_val, 0, sizeof(last_val));

   HyperVoice[0] = HyperVoice[1] = 0;
   HVoiceChanged = 0;
   HVoiceNext = 0;
   HVoiceClock = 0;
   HVoiceOutput[0] = HVoiceOutput[1] = 0;
   sound_test = 0;
   master_volume = 3;
   last_hv_val[0] = last_hv_val[1] = 0;
   HVoiceCtrl = 0;
   HVoiceChanCtrl = 0;

   for(y = 0; y < 2; y++)
      Blip_Buffer_clear(&sbuf[y], 1);
}
