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

#include <stdint.h>
#include <string.h>

#include <boolean.h>
#include <retro_inline.h>
#include <compat/msvc.h>

#include "state.h"

#define RLSB 		MDFNSTATE_RLSB	/* 0x80000000 */

/* Forward declaration */
int StateAction(StateMem *sm, int load, int data_only);

static INLINE void MDFN_en32lsb(uint8_t *buf, uint32_t morp)
{
   buf[0]=morp;
   buf[1]=morp>>8;
   buf[2]=morp>>16;
   buf[3]=morp>>24;
}

static INLINE uint32_t MDFN_de32lsb(const uint8_t *morp)
{
   return(morp[0]|(morp[1]<<8)|(morp[2]<<16)|((uint32_t)morp[3]<<24));
}

#ifdef MSB_FIRST
static INLINE void Endian_A64_Swap(void *src, uint32_t nelements)
{
   uint32_t i;
   uint8_t *nsrc = (uint8_t *)src;

   for(i = 0; i < nelements; i++)
   {
      unsigned z;
      uint8_t *base = &nsrc[i * 8];

      for(z = 0; z < 4; z++)
      {
         uint8_t tmp = base[z];

         base[z] = base[7 - z];
         base[7 - z] = tmp;
      }
   }
}

static INLINE void Endian_A32_Swap(void *src, uint32_t nelements)
{
   uint32_t i;
   uint8_t *nsrc = (uint8_t *)src;

   for(i = 0; i < nelements; i++)
   {
      uint8_t tmp1 = nsrc[i * 4];
      uint8_t tmp2 = nsrc[i * 4 + 1];

      nsrc[i * 4] = nsrc[i * 4 + 3];
      nsrc[i * 4 + 1] = nsrc[i * 4 + 2];

      nsrc[i * 4 + 2] = tmp2;
      nsrc[i * 4 + 3] = tmp1;
   }
}

static INLINE void Endian_A16_Swap(void *src, uint32_t nelements)
{
   uint32_t i;
   uint8_t *nsrc = (uint8_t *)src;

   for(i = 0; i < nelements; i++)
   {
      uint8_t tmp = nsrc[i * 2];

      nsrc[i * 2] = nsrc[i * 2 + 1];
      nsrc[i * 2 + 1] = tmp;
   }
}

static INLINE void FlipByteOrder(uint8_t *src, uint32_t count)
{
   uint8_t *start=src;
   uint8_t *end=src+count-1;

   if((count&1) || !count)
      return;         /* This shouldn't happen. */

   count >>= 1;

   while(count--)
   {
      uint8_t tmp;

      tmp=*end;
      *end=*start;
      *start=tmp;
      end--;
      start++;
   }
}

static void FlipElements(void *v, uint32_t bytesize, uint32_t flags)
{
   if(flags & MDFNSTATE_BOOL)
      return;

   if(flags & MDFNSTATE_RLSB64)
      Endian_A64_Swap(v, bytesize / sizeof(uint64_t));
   else if(flags & MDFNSTATE_RLSB32)
      Endian_A32_Swap(v, bytesize / sizeof(uint32_t));
   else if(flags & MDFNSTATE_RLSB16)
      Endian_A16_Swap(v, bytesize / sizeof(uint16_t));
   else if(flags & RLSB)
      FlipByteOrder((uint8_t*)v, bytesize);
}
#endif

static int32_t smem_read(StateMem *st, void *buffer, uint32_t len)
{
   if (len > st->len - st->loc)
      return 0;

   memcpy(buffer, st->data + st->loc, len);
   st->loc += len;

   return(len);
}

/* Always advances the position, so that a pass without a buffer
 * measures the state and an undersized buffer is never overrun.
 * MDFNSS_SaveSM() reports the latter. */
static void smem_write(StateMem *st, const void *buffer, uint32_t len)
{
   if (st->loc <= st->capacity && len <= st->capacity - st->loc)
      memcpy(st->data + st->loc, buffer, len);

   st->loc += len;

   if (st->loc > st->len)
      st->len = st->loc;
}

static int32_t smem_skip(StateMem *st, uint32_t len)
{
   if (len > st->len - st->loc)
      return(-1);

   st->loc += len;
   return(0);
}

static void smem_write32le(StateMem *st, uint32_t b)
{
   uint8_t s[4];
   MDFN_en32lsb(s, b);
   smem_write(st, s, 4);
}

static int smem_read32le(StateMem *st, uint32_t *b)
{
   uint8_t s[4];

   if(smem_read(st, s, 4) < 4)
      return(0);

   *b = MDFN_de32lsb(s);

   return(4);
}

static bool SubWrite(StateMem *st, SFORMAT *sf)
{
   /* Size can sometimes be zero, so also check for the text name.
    * These two should both be zero only at the end of a struct. */
   while(sf->size || sf->name)	
   {
      uint32_t bytesize;
      uint32_t data_pos;
      uint8_t name_len;

      if(!sf->size || !sf->v)
      {
         sf++;
         continue;
      }

      /* Link to another struct.	*/
      if(sf->size == (uint32_t)~0)		
      {
         if(!SubWrite(st, (SFORMAT *)sf->v))
            return(0);

         sf++;
         continue;
      }

      bytesize = sf->size;
      name_len = (uint8_t)strlen(sf->name);

      smem_write(st, &name_len, 1);
      smem_write(st, sf->name, name_len);
      smem_write32le(st, bytesize);

      data_pos = st->loc;

      /* Special case for the evil bool type, 
       * to convert bool to 1-byte elements. */
      if(sf->flags & MDFNSTATE_BOOL)
      {
         uint32_t bool_monster;
         for (bool_monster = 0; bool_monster < bytesize; bool_monster++)
         {
            uint8_t tmp_bool = ((bool *)sf->v)[bool_monster];
            smem_write(st, &tmp_bool, 1);
         }
      }
      else
         smem_write(st, sf->v, bytesize);

#ifdef MSB_FIRST
      /* States are little-endian: flip the copy in the state,
       * leaving the live variable alone. */
      if(st->loc <= st->capacity)
         FlipElements(st->data + data_pos, bytesize, sf->flags);
#else
      (void)data_pos;
#endif
      sf++; 
   }

   return true;
}

static int WriteStateChunk(StateMem *st, const char *sname, SFORMAT *sf)
{
   uint32_t data_start_pos;
   uint32_t end_pos;

   uint8_t sname_tmp[32];
   size_t sname_len = strlen(sname);

   memset(sname_tmp, 0, sizeof(sname_tmp));
   memcpy((char *)sname_tmp, sname, (sname_len < 32) ? sname_len : 32);

   smem_write(st, sname_tmp, 32);

   smem_write32le(st, 0); /* We'll come back and write this later. */

   data_start_pos = st->loc;

   if(!SubWrite(st, sf))
      return(0);

   end_pos = st->loc;

   st->loc = data_start_pos - 4;
   smem_write32le(st, end_pos - data_start_pos);
   st->loc = end_pos;

   return(1);
}

static SFORMAT *FindSF(const char *name, SFORMAT *sf)
{
   /* Size can sometimes be zero, so also check for the text name.  
    * These two should both be zero only at the end of a struct. */
   while(sf->size || sf->name) 
   {
      if(!sf->size || !sf->v)
      {
         sf++;
         continue;
      }

      /* Link to another SFORMAT structure. */
      if (sf->size == (uint32_t)~0) 
      {
         SFORMAT *temp_sf = FindSF(name, (SFORMAT*)sf->v);
         if (temp_sf)
            return temp_sf;
      }
      else
      {
         if (!strcmp(sf->name, name))
            return sf;
      }

      sf++;
   }

   return NULL;
}

static int ReadStateChunk(StateMem *st, SFORMAT *sf, uint32_t size)
{
   uint32_t temp = st->loc;

   while (st->loc - temp < size)
   {
      /* Don't change to char unless cast 
       * toa[0] to unsigned to smem_read() 
       * and other places. */
      uint8_t toa[1 + 256];	
      uint32_t recorded_size = 0;	/* In bytes */
      SFORMAT *tmp           = NULL;

      if(smem_read(st, toa, 1) != 1)
         return(0);

      if(smem_read(st, toa + 1, toa[0]) != toa[0])
         return 0;

      toa[1 + toa[0]] = 0;

      if(!smem_read32le(st, &recorded_size))
         return 0;

      tmp = FindSF((char*)toa + 1, sf);

      if(tmp)
      {
         uint32_t expected_size = tmp->size;	/* In bytes */

         if(recorded_size != expected_size)
         {
            if(smem_skip(st, recorded_size) < 0)
               return(0);
         }
         else
         {
            if(smem_read(st, tmp->v, expected_size) != (int32_t)expected_size)
               return 0;

            if(tmp->flags & MDFNSTATE_BOOL)
            {
               int32_t bool_monster;
               /* Converting downwards is necessary 
                * for the case of sizeof(bool) > 1 */
               for(bool_monster = expected_size - 1; bool_monster >= 0; bool_monster--)
                  ((bool *)tmp->v)[bool_monster] = ((uint8_t *)tmp->v)[bool_monster];
            }

#ifdef MSB_FIRST
            FlipElements(tmp->v, expected_size, tmp->flags);
#endif
         }
      }
      else
      {
         if(smem_skip(st, recorded_size) < 0)
            return(0);
      }
   }

   return 1;
}

int MDFNSS_StateAction(void *st_p, int load, int data_only, SFORMAT *sf, const char *name, bool optional)
{
   char sname[32];
   uint32_t start;
   uint32_t section_size = 0;
   int ret               = optional;
   StateMem *st          = (StateMem*)st_p;

   if(!load)
      return WriteStateChunk(st, name, sf);

   start = st->loc;

   while(smem_read(st, sname, 32) == 32)
   {
      if(!smem_read32le(st, &section_size))
         break;

      if(!strncmp(sname, name, 32))
      {
         ret = ReadStateChunk(st, sf, section_size);
         break;
      }

      if(smem_skip(st, section_size) < 0)
         return(0);
   }

   /* Sections are looked up from the same position every time */
   st->loc = start;

   return ret;
}

int MDFNSS_SaveSM(void *st_p, int a, int b, const void*c, const void*d, const void*e)
{
   uint32_t sizy;
   uint8_t header[32];
   StateMem *st = (StateMem*)st_p;
   static const char *header_magic = "MDFNSVST";
   int neowidth = 0, neoheight = 0;

   memset(header, 0, sizeof(header));
   memcpy(header, header_magic, 8);

   MDFN_en32lsb(header + 16, MEDNAFEN_VERSION_NUMERIC);
   MDFN_en32lsb(header + 24, neowidth);
   MDFN_en32lsb(header + 28, neoheight);
   smem_write(st, header, 32);

   if(!StateAction(st, 0, 0))
      return(0);

   sizy = st->loc;
   st->loc = 16 + 4;
   smem_write32le(st, sizy);
   st->loc = sizy;

   /* Without a buffer this was only a measuring pass */
   return(!st->data || sizy <= st->capacity);
}

int MDFNSS_LoadSM(void *st_p, int a, int b)
{
   uint8_t header[32];
   uint32_t stateversion;
   StateMem *st = (StateMem*)st_p;

   if(smem_read(st, header, 32) != 32)
      return(0);

   if(memcmp(header, "MEDNAFENSVESTATE", 16) && memcmp(header, "MDFNSVST", 8))
      return(0);

   stateversion = MDFN_de32lsb(header + 16);

   return(StateAction(st, stateversion, 0));
}
