/* V30MZ: cycle accounting and prefix decoding. */

#include <setjmp.h>
#include <stdio.h>
#include <string.h>

#include "mednafen/wswan/wswan.h"
#include "mednafen/state.h"
#include "mednafen/wswan/v30mz.h"
#include "mednafen/wswan/interrupt.h"

#define CODE_SEG  0x1000
#define CODE      (CODE_SEG << 4)
#define READ_MAX  20000

static uint8 ram[1 << 20];
static jmp_buf runaway;
static long reads;
static int failures;

static uint8 read_mem(uint32 addr)
{
   if (++reads > READ_MAX)
      longjmp(runaway, 1);
   return ram[addr & 0xFFFFF];
}

static void write_mem(uint32 addr, uint8 val) { ram[addr & 0xFFFFF] = val; }
static uint8 read_port(uint32 port)           { (void)port; return 0; }
static void write_port(uint32 port, uint8 val) { (void)port; (void)val; }

/* The CPU core's only dependencies on the rest of the emulator */
bool WSwan_InterruptPending;
void WSwan_InterruptCheck(void)
{
   if (WSwan_InterruptPending)
      v30mz_int(0x20, false);
}

int MDFNSS_StateAction(void *st, int load, int data_only, SFORMAT *sf,
      const char *name, bool optional)
{
   (void)st; (void)load; (void)data_only; (void)sf; (void)name; (void)optional;
   return 1;
}

static void check(int ok, const char *what)
{
   printf("%s: %s\n", ok ? "ok  " : "FAIL", what);
   if (!ok)
      failures++;
}

static void setup(const uint8 *code, unsigned len)
{
   memset(ram, 0x90, sizeof(ram));
   memcpy(ram + CODE, code, len);
   v30mz_reset();
   v30mz_set_reg(NEC_PS,  CODE_SEG);
   v30mz_set_reg(NEC_PC,  0);
   v30mz_set_reg(NEC_SS,  0x3000);
   v30mz_set_reg(NEC_SP,  0x1000);
   v30mz_set_reg(NEC_DS0, 0x4000);
   v30mz_set_reg(NEC_DS1, 0x5000);
   reads = 0;
}

/* Fills the code segment with a byte pair; the CPU must hand back control. */
static int returns_from(uint8 a, uint8 b)
{
   unsigned i;
   setup(&a, 1);
   for (i = 0; i < 0x10000; i += 2)
   {
      ram[CODE + i]     = a;
      ram[CODE + i + 1] = b;
   }
   if (setjmp(runaway))
      return 0;
   v30mz_execute(256);
   return 1;
}

/* Runs until PC has passed len bytes, one instruction at a time. */
static unsigned cycles_for(const uint8 *code, unsigned len)
{
   setup(code, len);
   if (setjmp(runaway))
      return 0;
   while (v30mz_get_reg(NEC_PC) < len)
      v30mz_execute(1 - v30mz_ICount);
   return v30mz_timestamp;
}

/* Divides DX:AX or AX by BX or BL. Returns AX, or -1 if the CPU trapped. */
static long idiv(const uint8 *code, uint16 dx, uint16 ax, uint16 bx)
{
   setup(code, 2);
   ram[0] = 0x00; /* vector 0: 2000:0100 */
   ram[1] = 0x01;
   ram[2] = 0x00;
   ram[3] = 0x20;
   v30mz_set_reg(NEC_DW, dx);
   v30mz_set_reg(NEC_AW, ax);
   v30mz_set_reg(NEC_BW, bx);
   v30mz_execute(1);
   return (v30mz_get_reg(NEC_PS) == 0x2000) ? -1 : (long)v30mz_get_reg(NEC_AW);
}

/* Runs ADC or SBB AL, BL with the carry set and returns the flags. */
static unsigned flags_after(uint8 opcode, uint8 al, uint8 bl)
{
   uint8 code[2];
   code[0] = opcode;
   code[1] = 0xc3;
   setup(code, 2);
   v30mz_set_reg(NEC_AW, al);
   v30mz_set_reg(NEC_BW, bl);
   v30mz_set_reg(NEC_FLAGS, 1);
   v30mz_execute(1);
   return v30mz_get_reg(NEC_FLAGS);
}

/* Returns the address that the first interrupt or trap was taken at, with an
 * interrupt pending all along. */
static long taken_at(const uint8 *code, unsigned len, unsigned flags, bool irq)
{
   long ret = -1;
   unsigned i;

   setup(code, len);
   for (i = 0; i < 12; i++)
      ram[i * 4 + 3] = 0x20; /* All vectors: 2000:0000 */
   for (i = 0; i < 12; i++)
      ram[i * 4] = ram[i * 4 + 1] = ram[i * 4 + 2] = 0;
   v30mz_set_reg(NEC_BW, 0x3000);
   v30mz_set_reg(NEC_FLAGS, flags);
   ram[0x31000] = 0x00; /* Popped flags: IF */
   ram[0x31001] = 0x02;
   WSwan_InterruptPending = irq;
   for (i = 0; i < 8 && ret < 0; i++)
   {
      v30mz_execute(1 - v30mz_ICount);
      if (v30mz_get_reg(NEC_PS) == 0x2000)
      {
         unsigned sp = 0x30000 + v30mz_get_reg(NEC_SP);
         ret = ram[sp] | (ram[sp + 1] << 8);
      }
   }
   WSwan_InterruptPending = false;
   return ret;
}

int main(void)
{
   static const uint8 poll_op[]     = { 0x9b };
   static const uint8 jmp[][2]      = { { 0xeb, 0x10 }, { 0xeb, 0x11 } };
   static const uint8 es_mov[]      = { 0x26, 0xa0, 0x34, 0x12 };
   static const uint8 many_es_mov[] = { 0x2e, 0x36, 0xf0, 0x26, 0xa0, 0x34, 0x12, 0xa0, 0x34, 0x12 };
   static const uint8 rep_es[]      = { 0xf3, 0x26, 0xa4 };
   static const uint8 es_rep[]      = { 0x26, 0xf3, 0xa4 };
   static const uint8 enter[]       = { 0xc8, 0x10, 0x00, 0x02 };
   static const uint8 pop_sp[]      = { 0x5c };
   static const uint8 aam_7[]       = { 0xd4, 0x07 };
   static const uint8 lds_wrap[]    = { 0xc5, 0x07 };
   static const uint8 call_far[]    = { 0xff, 0x1f };
   static const uint8 idiv8[]       = { 0xf6, 0xfb };
   static const uint8 idiv16[]      = { 0xf7, 0xfb };
   static const uint8 sti[]         = { 0xfb, 0x90, 0x90 };
   static const uint8 sti_sti[]     = { 0xfb, 0xfb, 0x90 };
   static const uint8 sti_cli[]     = { 0xfb, 0xfa, 0x90 };
   static const uint8 popf[]        = { 0x9d, 0x90, 0x90 };
   static const uint8 mov_ss[]      = { 0xfb, 0x8e, 0xd3, 0x90 };
   static const uint8 nops[]        = { 0x90, 0x90, 0x90 };
   static const uint8 rep_mixed[][5] = {
      { 0xf3, 0x26, 0x26, 0x26, 0xa4 }, { 0x26, 0xf3, 0xf3, 0xf3, 0xa4 }, { 0x2e, 0xf3, 0x36, 0x26, 0xa4 }
   };
   static const uint8 undefined[][2] = {
      { 0xf6, 0xc8 }, { 0xf7, 0xc8 }, { 0xfe, 0xd0 }, { 0xfe, 0xd8 },
      { 0xfe, 0xe0 }, { 0xfe, 0xe8 }, { 0xfe, 0xf0 }, { 0xfe, 0xf8 },
      { 0xff, 0xff }
   };
   static const uint8 prefixes[] = { 0x26, 0x2e, 0x36, 0x3e, 0xf0, 0xf2, 0xf3 };
   char what[64];
   unsigned i, k;

   v30mz_init(read_mem, write_mem, read_port, write_port);

   check(cycles_for(poll_op, 1) == 10, "POLL takes 10 cycles");
   check(cycles_for(jmp[0], 2) + 1 == cycles_for(jmp[1], 2), "a branch to an odd address takes a cycle more");

   for (i = 0; i < sizeof(undefined) / sizeof(undefined[0]); i++)
   {
      sprintf(what, "segment of %02X %02X returns", undefined[i][0], undefined[i][1]);
      check(returns_from(undefined[i][0], undefined[i][1]), what);
   }

   cycles_for(es_mov, sizeof(es_mov));
   setup(es_mov, sizeof(es_mov));
   ram[0x51234] = 0xAB;
   v30mz_execute(1);
   check((v30mz_get_reg(NEC_AW) & 0xFF) == 0xAB, "segment override is applied");

   setup(many_es_mov, sizeof(many_es_mov));
   ram[0x51234] = 0xAB;
   ram[0x41234] = 0xCD;
   v30mz_execute(1);
   check((v30mz_get_reg(NEC_AW) & 0xFF) == 0xAB && v30mz_get_reg(NEC_PC) == 7,
         "last of several overrides wins");
   v30mz_execute(1 - v30mz_ICount);
   check((v30mz_get_reg(NEC_AW) & 0xFF) == 0xCD, "override ends with its instruction");

   check(idiv(idiv16, 0x8000, 0x0000, 0xffff) == -1, "IDIV of 80000000 by -1 traps");
   check(idiv(idiv16, 0xffff, 0x0000, 0x0001) == -1, "IDIV with a quotient of -65536 traps");
   check(idiv(idiv16, 0xffff, 0x8000, 0x0001) == -1, "IDIV with a quotient of -32768 traps");
   check(idiv(idiv8,  0x0000, 0x0080, 0x0001) == -1, "IDIV with a quotient of 128 traps");
   check(idiv(idiv8,  0x0000, 0xff80, 0x0001) == -1, "IDIV with a quotient of -128 traps");
   check(idiv(idiv8,  0x0000, 0xff81, 0x0001) == 0x0081, "IDIV with a quotient of -127");
   check(idiv(idiv8,  0x0000, 0x8000, 0x0000) == 0x0081, "IDIV of 8000 by 0 does not trap");

   check((flags_after(0x12, 0x00, 0x7f) & 0x810) == 0x810,
         "ADC of 7F and carry overflows and half-carries");
   check((flags_after(0x1a, 0x00, 0x7f) & 0x810) == 0x010,
         "SBB of 7F and borrow only half-borrows");
   check((flags_after(0x1a, 0xff, 0x7f) & 0x810) == 0x810,
         "SBB of 7F and borrow from -1 overflows and half-borrows");

   check(taken_at(sti, 3, 0, true) == 2, "interrupt is taken one instruction after STI");
   check(taken_at(sti_sti, 3, 0, true) == 2, "a second STI does not delay it further");
   check(taken_at(sti_cli, 3, 0, true) == -1, "CLI after STI holds it off");
   check(taken_at(popf, 3, 0, true) == 2, "interrupt is taken one instruction after POPF");
   check(taken_at(mov_ss, 4, 0, true) == 4, "MOV SS delays it by one instruction");
   check(taken_at(nops, 3, 0x0100, false) == 1, "trap is taken after one instruction");
   check(taken_at(nops, 3, 0x0300, true) == 1, "trap comes before a delayed interrupt");
   check(taken_at(sti, 3, 0x0100, false) == 1, "STI does not delay the trap");

   for (k = 0; k < 3; k++)
   {
      int same = 1;

      setup(rep_mixed[k], 5);
      for (i = 0; i < 200; i++)
         ram[0x50000 + i] = (uint8)(i * 7 + 1);
      v30mz_set_reg(NEC_IX, 0);
      v30mz_set_reg(NEC_IY, 0x800);
      v30mz_set_reg(NEC_CW, 200);
      while (v30mz_get_reg(NEC_PC) < 5)
      {
         v30mz_execute(16);
         /* It starts over from the first prefix */
         same &= v30mz_get_reg(NEC_PC) == 0 || v30mz_get_reg(NEC_CW) == 0;
      }
      for (i = 0; i < 200; i++)
         same &= ram[0x50800 + i] == (uint8)(i * 7 + 1);
      check(same && v30mz_get_reg(NEC_CW) == 0, "REP MOVSB with many prefixes resumes");
   }

   /* The outer frame pointer is copied to the address after it */
   setup(enter, sizeof(enter));
   v30mz_set_reg(NEC_BP, 0x0ffd);
   ram[0x30FFB] = 0x34;
   ram[0x30FFC] = 0x12;
   v30mz_execute(1);
   check(ram[0x30FFC] == 0x34 && ram[0x30FFD] == 0x12,
         "ENTER copies a frame pointer from the calling frame");
   check(v30mz_get_reg(NEC_BP) == 0x0ffe && v30mz_get_reg(NEC_SP) == 0x0fea
         && ram[0x30FFA] == 0xfe && ram[0x30FFB] == 0x0f,
         "ENTER sets up the new frame last");

   setup(pop_sp, sizeof(pop_sp));
   ram[0x31000] = 0x34;
   ram[0x31001] = 0x12;
   v30mz_execute(1);
   check(v30mz_get_reg(NEC_SP) == 0x1234, "POP SP loads the popped value");

   setup(aam_7, sizeof(aam_7));
   v30mz_set_reg(NEC_AW, 52);
   v30mz_execute(1);
   check(v30mz_get_reg(NEC_AW) == 0x0703, "AAM divides by its operand");

   /* A far pointer across a 64KB boundary, and one across a segment's end */
   setup(lds_wrap, sizeof(lds_wrap));
   v30mz_set_reg(NEC_DS0, 0x4001);
   v30mz_set_reg(NEC_BW, 0xffee);
   ram[0x50000] = 0x78;
   ram[0x50001] = 0x56;
   v30mz_execute(1);
   check(v30mz_get_reg(NEC_DS0) == 0x5678, "LDS reads past a 64KB boundary");
   setup(lds_wrap, sizeof(lds_wrap));
   v30mz_set_reg(NEC_DS0, 0x4001);
   v30mz_set_reg(NEC_BW, 0xfffe);
   ram[0x40010] = 0x78;
   ram[0x40011] = 0x56;
   v30mz_execute(1);
   check(v30mz_get_reg(NEC_DS0) == 0x5678, "LDS wraps at the end of the segment");

   /* The return address lands on the pointer */
   setup(call_far, sizeof(call_far));
   v30mz_set_reg(NEC_DS0, 0x3000);
   v30mz_set_reg(NEC_BW, 0x0ffc);
   v30mz_execute(1);
   check(v30mz_get_reg(NEC_PS) == CODE_SEG && v30mz_get_reg(NEC_PC) == 2,
         "CALL FAR pushes before it reads the target");

   for (k = 0; k < 2; k++)
   {
      int same = 1;
      setup(k ? es_rep : rep_es, 3);
      for (i = 0; i < 200; i++)
         ram[0x50000 + i] = (uint8)(i * 7 + 1);
      v30mz_set_reg(NEC_IX, 0);
      v30mz_set_reg(NEC_IY, 0x800);
      v30mz_set_reg(NEC_CW, 200);
      /* Small budgets interrupt and resume the transfer */
      while (v30mz_get_reg(NEC_PC) < 3)
         v30mz_execute(16);
      for (i = 0; i < 200; i++)
         same &= ram[0x50800 + i] == (uint8)(i * 7 + 1);
      check(same && v30mz_get_reg(NEC_CW) == 0, k
            ? "override + REP MOVSB resumes" : "REP + override MOVSB resumes");
   }

   /* Last, because decoding these recursively exhausts the stack */
   for (i = 0; i < sizeof(prefixes); i++)
   {
      sprintf(what, "segment of %02X prefixes returns", prefixes[i]);
      check(returns_from(prefixes[i], prefixes[i]), what);
   }

   printf("%d failure(s)\n", failures);
   return failures != 0;
}
