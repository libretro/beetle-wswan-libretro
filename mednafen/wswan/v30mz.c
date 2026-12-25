/****************************************************************************

	NEC V30MZ emulator

	Stripped out non-V30MZ clock counts and code.

	Small changes made by dox@space.pl (Corrected bug in NEG instruction , different AUX flag handling in some opcodes)	

    (Re)Written June-September 2000 by Bryan McPhail (mish@tendril.co.uk) based
	on code by Oliver Bergmann (Raul_Bloodworth@hotmail.com) who based code
	on the i286 emulator by Fabrice Frances which had initial work based on
	David Hedley's pcemu(!).

****************************************************************************/

/* This NEC V30MZ emulator may be used for purposes both commercial and noncommercial if you give the author, Bryan McPhail, 
   a small credit somewhere(such as in the documentation for an executable package).
*/

/*
 TODO:
	Implement bus lock fully(prevent interrupts from occuring during a REP sequence, I think...), taking into account
		HLT emulation to prevent deadlocks!
	
	Implement better prefix emulation.  It's extremely kludgey right now.

	Implement prefetch/pipeline emulation.
*/

#include <string.h>

#include "interrupt.h"
#include "wswan.h"
#include "wswan-memory.h"

#include "v30mz.h"

#include "../state_inline.h"

typedef enum { DS1, PS, SS, DS0 } SREGS;
typedef enum { AW, CW, DW, BW, SP, BP, IX, IY } WREGS;

typedef enum
{
#ifdef MSB_FIRST
   AH,AL,
   CH,CL,
   DH,DL,
   BH,BL,
   SPH,SPL,
   BPH,BPL,
   IXH,IXL,
   IYH,IYL
#else
   AL,AH,
   CL,CH,
   DL,DH,
   BL,BH,
   SPL,SPH,
   BPL,BPH,
   IXL,IXH,
   IYL,IYH
#endif
} BREGS;

/* parameter x = result, y = source 1, z = source 2 */

#define SetDF(x)		(I.DF = (x))

#define SetCFB(x)		(I.CarryVal = (x) & 0x100)
#define SetCFW(x)		(I.CarryVal = (x) & 0x10000)

#define SetAF(x,y,z)	(I.AuxVal = ((x) ^ ((y) ^ (z))) & 0x10)


#define SetSZPF_Byte(x) (I.SignVal=I.ZeroVal=I.ParityVal=(int8)(x))
#define SetSZPF_Word(x) (I.SignVal=I.ZeroVal=I.ParityVal=(int16)(x))

#define SetOFW_Add(x,y,z)	(I.OverVal = ((x) ^ (y)) & ((x) ^ (z)) & 0x8000)
#define SetOFB_Add(x,y,z)	(I.OverVal = ((x) ^ (y)) & ((x) ^ (z)) & 0x80)
#define SetOFW_Sub(x,y,z)	(I.OverVal = ((z) ^ (y)) & ((z) ^ (x)) & 0x8000)
#define SetOFB_Sub(x,y,z)	(I.OverVal = ((z) ^ (y)) & ((z) ^ (x)) & 0x80)

#define ADDB { uint32 res=dst+src; SetCFB(res); SetOFB_Add(res,src,dst); SetAF(res,src,dst); SetSZPF_Byte(res); dst=(uint8)res; }
#define ADDW { uint32 res=dst+src; SetCFW(res); SetOFW_Add(res,src,dst); SetAF(res,src,dst); SetSZPF_Word(res); dst=(uint16)res; }

#define SUBB { uint32 res=dst-src; SetCFB(res); SetOFB_Sub(res,src,dst); SetAF(res,src,dst); SetSZPF_Byte(res); dst=(uint8)res; }
#define SUBW { uint32 res=dst-src; SetCFW(res); SetOFW_Sub(res,src,dst); SetAF(res,src,dst); SetSZPF_Word(res); dst=(uint16)res; }

/* With carry or borrow. It only counts towards the result: added to src, it
 * would change the sign and the low digit the flags are derived from. */
#define ADCB { uint32 res=dst+src+CF; SetCFB(res); SetOFB_Add(res,src,dst); SetAF(res,src,dst); SetSZPF_Byte(res); dst=(uint8)res; }
#define ADCW { uint32 res=dst+src+CF; SetCFW(res); SetOFW_Add(res,src,dst); SetAF(res,src,dst); SetSZPF_Word(res); dst=(uint16)res; }

#define SBBB { uint32 res=dst-src-CF; SetCFB(res); SetOFB_Sub(res,src,dst); SetAF(res,src,dst); SetSZPF_Byte(res); dst=(uint8)res; }
#define SBBW { uint32 res=dst-src-CF; SetCFW(res); SetOFW_Sub(res,src,dst); SetAF(res,src,dst); SetSZPF_Word(res); dst=(uint16)res; }

#define ORB dst|=src; I.CarryVal=I.OverVal=I.AuxVal=0; SetSZPF_Byte(dst)
#define ORW dst|=src; I.CarryVal=I.OverVal=I.AuxVal=0; SetSZPF_Word(dst)

#define ANDB dst&=src; I.CarryVal=I.OverVal=I.AuxVal=0; SetSZPF_Byte(dst)
#define ANDW dst&=src; I.CarryVal=I.OverVal=I.AuxVal=0; SetSZPF_Word(dst)

#define XORB dst^=src; I.CarryVal=I.OverVal=I.AuxVal=0; SetSZPF_Byte(dst)
#define XORW dst^=src; I.CarryVal=I.OverVal=I.AuxVal=0; SetSZPF_Word(dst)

#define CF		(I.CarryVal!=0)
#define SF		(I.SignVal<0)
#define ZF		(I.ZeroVal==0)
#define PF		parity_table[(uint8)I.ParityVal]
#define AF		(I.AuxVal!=0)
#define FLAG_O		(I.OverVal!=0)

/************************************************************************/

#define DefaultBase(Seg) ((seg_prefix && (Seg==DS0 || Seg==SS)) ? prefix_base : I.sregs[Seg] << 4)

#define GetMemB(Seg,Off) ((uint8)PhysRead8((DefaultBase(Seg)+(Off))))
#define GetMemW(Seg,Off) ((uint16)PhysRead16((DefaultBase(Seg)+(Off))))

#define PutMemB(Seg,Off,x) { PhysWrite8((DefaultBase(Seg)+(Off)),(x)); }
#define PutMemW(Seg,Off,x) { PhysWrite16((DefaultBase(Seg)+(Off)),(x)); }

/* Todo:  Remove these later - plus readword could overflow */
#define ReadByte(ea) ((uint8)PhysRead8((ea)))
#define ReadWord(ea) (PhysRead16((ea)))
#define WriteByte(ea,val) { PhysWrite8((ea),val); }
#define WriteWord(ea,val) { PhysWrite16((ea),val); }

#define read_port(port) cpu_readport(port)
#define write_port(port,val) cpu_writeport(port,val)

/* Cycle count macros:
	CLK  - cycle count is the same on all processors
	CLKM - cycle count for reg/mem instructions


	Prefetch & buswait time is not emulated.
	Extra cycles for PUSH'ing or POP'ing registers to odd addresses is not emulated.
*/

#define CLK(cycles) { v30mz_ICount -= cycles; }

/* Going to an odd address takes a cycle more */
#define CLK_ODD CLK(I.pc & 1)

#define CLKM(mcount, ccount) { if(ModRM >=0xc0 ) { CLK(ccount);} else {CLK(mcount);} }


#define PUSH(val) \
{ \
   I.regs.w[SP] -= 2; \
   WriteWord((((I.sregs[SS]<<4)+I.regs.w[SP])),val); \
}

#define POP(var) \
{ \
   uint32 pop_addr = (I.sregs[SS]<<4)+I.regs.w[SP]; \
   I.regs.w[SP]+=2; \
   var = ReadWord(pop_addr); \
}

#define POPNOVAR() \
{ \
   ReadWord((((I.sregs[SS]<<4)+I.regs.w[SP]))); \
   I.regs.w[SP]+=2; \
}

#define FETCH (PhysRead8((I.sregs[PS]<<4)+I.pc++))
#define FETCHOP (PhysFetch8((I.sregs[PS]<<4)+I.pc++))
#define FETCHuint16(var) { var=PhysRead16((((I.sregs[PS]<<4)+I.pc))); I.pc+=2; }

#define GetModRM uint32 ModRM=PhysRead8((I.sregs[PS]<<4)+I.pc++)

#define CompressFlags() (uint16)(CF | (PF << 2) | (AF << 4) | (ZF << 6) \
				| (SF << 7) | (I.TF << 8) | (I.IF << 9) \
				| (I.DF << 10) | (FLAG_O << 11) | (0xF002))

/* Interrupts are accepted from one instruction after they are enabled */
#define SetIF(x) \
{ \
	if((x) && !I.IF) \
		Attention |= ATTENTION_NO_IRQ; \
	I.IF = (x); \
}

#define ExpandFlags(f) \
{ \
	I.CarryVal = (f) & 1; \
	I.ParityVal = !((f) & 4); \
	I.AuxVal = (f) & 16; \
	I.ZeroVal = !((f) & 64); \
	I.SignVal = (f) & 128 ? -1 : 0; \
	I.TF = ((f) & 256) == 256; \
	SetIF(((f) & 512) == 512); \
	Attention = (Attention & ~ATTENTION_TRAP) | (I.TF ? ATTENTION_TRAP : 0); \
	I.DF = ((f) & 1024) == 1024; \
	I.OverVal = (f) & 2048; \
}



#define IncWordReg(Reg) 					\
	unsigned tmp = (unsigned)I.regs.w[Reg]; \
	unsigned tmp1 = tmp+1;					\
	I.OverVal = (tmp == 0x7fff); 			\
	SetAF(tmp1,tmp,1);						\
	SetSZPF_Word(tmp1); 					\
	I.regs.w[Reg]=tmp1



#define DecWordReg(Reg) 					\
	unsigned tmp = (unsigned)I.regs.w[Reg]; \
    unsigned tmp1 = tmp-1; 					\
	I.OverVal = (tmp == 0x8000); 			\
    SetAF(tmp1,tmp,1); 						\
    SetSZPF_Word(tmp1); 					\
	I.regs.w[Reg]=tmp1

#define JMP(flag)							\
	int tmp = (int)((int8)FETCH);			\
	if (flag)								\
	{										\
		I.pc = (uint16)(I.pc+tmp);			\
		CLK(4);	\
		CLK_ODD;	\
		break;								\
	}

#define XchgAWReg(Reg) 						\
    uint16 tmp; 								\
	tmp = I.regs.w[Reg]; 					\
	I.regs.w[Reg] = I.regs.w[AW]; 			\
	I.regs.w[AW] = tmp

typedef union
{                   /* eight general registers */
   uint16 w[8];    /* viewed as 16 bits registers */
   uint8  b[16];   /* or as 8 bit registers */
} v30mz_basicregs_t;

typedef struct
{
   v30mz_basicregs_t regs;
   uint16	sregs[4];

   uint16	pc;

   int32	SignVal;
   uint32  AuxVal, OverVal, ZeroVal, CarryVal, ParityVal; /* 0 or non-0 valued flags */
   uint8 TF, IF, DF;
} v30mz_regs_t;

static void (*cpu_writemem20)(uint32,uint8) = NULL;
static uint8 (*cpu_readport)(uint32) = NULL;
static void (*cpu_writeport)(uint32, uint8) = NULL;
static uint8 (*cpu_readmem20)(uint32) = NULL;

const uint8 *v30mz_read_map[16];
uint8 *v30mz_ram;
uint8 v30mz_ram_plain[1024];

/* Opcode fetches use this directly; everything else goes through
 * PhysRead8() to keep RunOpcodes() compact. */
static INLINE uint8 PhysFetch8(uint32 addr)
{
   const uint8 *bank = v30mz_read_map[(addr >> 16) & 0xF];

   if(bank)
      return bank[addr & 0xFFFF];
   return cpu_readmem20(addr);
}

static uint8 PhysRead8(uint32 addr)
{
   return PhysFetch8(addr);
}

static uint16 PhysRead16(uint32 addr)
{
   const uint8 *bank = v30mz_read_map[(addr >> 16) & 0xF];
   uint16 ret;

   if(bank && (addr & 0xFFFF) != 0xFFFF)
   {
      bank += addr & 0xFFFF;
      return bank[0] | (bank[1] << 8);
   }

   ret  = PhysFetch8(addr);
   ret |= PhysFetch8(addr + 1) << 8;
   return ret;
}

static void PhysWrite8(uint32 addr, uint8 val)
{
   if(addr < 0x10000 && v30mz_ram_plain[addr >> 6])
      v30mz_ram[addr] = val;
   else
      cpu_writemem20(addr, val);
}

static void PhysWrite16(uint32 addr, uint16 val)
{
   if(addr < 0xFFFF && v30mz_ram_plain[addr >> 6]
         && v30mz_ram_plain[(addr + 1) >> 6])
   {
      uint8 *ram = v30mz_ram + addr;
      ram[0]     = (uint8)val;
      ram[1]     = val >> 8;
   }
   else
   {
      cpu_writemem20(addr, (uint8)val);
      cpu_writemem20(addr + 1, val >> 8);
   }
}

/***************************************************************************/
/* cpu state                                                               */
/***************************************************************************/

uint32 v30mz_budget_end;
uint32 v30mz_epoch;
int32 v30mz_ICount;

static v30mz_regs_t I;
static bool InHLT;

/* What to do before the next instruction */
#define ATTENTION_TRAP    0x01 /* The trap flag is set: arm the trap */
#define ATTENTION_ARMED   0x02 /* Take the trap */
#define ATTENTION_NO_POLL 0x04 /* Accept neither an interrupt nor the trap */
#define ATTENTION_NO_IRQ  0x08 /* Do not accept an interrupt */
static uint8 Attention;

static uint32 prefix_base;	/* base address of the latest prefix segment */
static int8 seg_prefix;		/* prefix segment indicator */

static uint32 EA;
static uint16 EO;
static uint16 E16;

static unsigned EA_000(void) { CLK(2); EO=I.regs.w[BW]+I.regs.w[IX]; EA=DefaultBase(DS0)+EO; return EA; }
static unsigned EA_001(void) { CLK(2); EO=I.regs.w[BW]+I.regs.w[IY]; EA=DefaultBase(DS0)+EO; return EA; }
static unsigned EA_002(void) { CLK(2); EO=I.regs.w[BP]+I.regs.w[IX]; EA=DefaultBase(SS)+EO; return EA; }
static unsigned EA_003(void) { CLK(2); EO=I.regs.w[BP]+I.regs.w[IY]; EA=DefaultBase(SS)+EO; return EA; }
static unsigned EA_004(void) { EO=I.regs.w[IX]; EA=DefaultBase(DS0)+EO; return EA; }
static unsigned EA_005(void) { EO=I.regs.w[IY]; EA=DefaultBase(DS0)+EO; return EA; }
static unsigned EA_006(void) { EO=FETCH; EO+=FETCH<<8; EA=DefaultBase(DS0)+EO; return EA; }
static unsigned EA_007(void) { EO=I.regs.w[BW]; EA=DefaultBase(DS0)+EO; return EA; }

static unsigned EA_100(void) { CLK(2); EO=(I.regs.w[BW]+I.regs.w[IX]+(int8)FETCH); EA=DefaultBase(DS0)+EO; return EA; }
static unsigned EA_101(void) { CLK(2); EO=(I.regs.w[BW]+I.regs.w[IY]+(int8)FETCH); EA=DefaultBase(DS0)+EO; return EA; }
static unsigned EA_102(void) { CLK(2); EO=(I.regs.w[BP]+I.regs.w[IX]+(int8)FETCH); EA=DefaultBase(SS)+EO; return EA; }
static unsigned EA_103(void) { CLK(2); EO=(I.regs.w[BP]+I.regs.w[IY]+(int8)FETCH); EA=DefaultBase(SS)+EO; return EA; }
static unsigned EA_104(void) { EO=(I.regs.w[IX]+(int8)FETCH); EA=DefaultBase(DS0)+EO; return EA; }
static unsigned EA_105(void) { EO=(I.regs.w[IY]+(int8)FETCH); EA=DefaultBase(DS0)+EO; return EA; }
static unsigned EA_106(void) { EO=(I.regs.w[BP]+(int8)FETCH); EA=DefaultBase(SS)+EO; return EA; }
static unsigned EA_107(void) { EO=(I.regs.w[BW]+(int8)FETCH); EA=DefaultBase(DS0)+EO; return EA; }

static unsigned EA_200(void) { CLK(2); E16=FETCH; E16+=FETCH<<8; EO=I.regs.w[BW]+I.regs.w[IX]+(int16)E16; EA=DefaultBase(DS0)+EO; return EA; }
static unsigned EA_201(void) { CLK(2); E16=FETCH; E16+=FETCH<<8; EO=I.regs.w[BW]+I.regs.w[IY]+(int16)E16; EA=DefaultBase(DS0)+EO; return EA; }
static unsigned EA_202(void) { CLK(2); E16=FETCH; E16+=FETCH<<8; EO=I.regs.w[BP]+I.regs.w[IX]+(int16)E16; EA=DefaultBase(SS)+EO; return EA; }
static unsigned EA_203(void) { CLK(2); E16=FETCH; E16+=FETCH<<8; EO=I.regs.w[BP]+I.regs.w[IY]+(int16)E16; EA=DefaultBase(SS)+EO; return EA; }
static unsigned EA_204(void) { E16=FETCH; E16+=FETCH<<8; EO=I.regs.w[IX]+(int16)E16; EA=DefaultBase(DS0)+EO; return EA; }
static unsigned EA_205(void) { E16=FETCH; E16+=FETCH<<8; EO=I.regs.w[IY]+(int16)E16; EA=DefaultBase(DS0)+EO; return EA; }
static unsigned EA_206(void) { E16=FETCH; E16+=FETCH<<8; EO=I.regs.w[BP]+(int16)E16; EA=DefaultBase(SS)+EO; return EA; }
static unsigned EA_207(void) { E16=FETCH; E16+=FETCH<<8; EO=I.regs.w[BW]+(int16)E16; EA=DefaultBase(DS0)+EO; return EA; }

/* Without a memory operand to encode, LEA, LDS, LES, BOUND and the far jumps and calls
 * add up another pair of registers. */
static unsigned EA_300(void) { EO=I.regs.w[BW]+I.regs.w[AW]; EA=DefaultBase(DS0)+EO; return EA; }
static unsigned EA_301(void) { EO=I.regs.w[BW]+I.regs.w[CW]; EA=DefaultBase(DS0)+EO; return EA; }
static unsigned EA_302(void) { EO=I.regs.w[BP]+I.regs.w[DW]; EA=DefaultBase(SS)+EO; return EA; }
static unsigned EA_303(void) { EO=I.regs.w[BP]+I.regs.w[BW]; EA=DefaultBase(SS)+EO; return EA; }
static unsigned EA_304(void) { EO=I.regs.w[IX]+I.regs.w[SP]; EA=DefaultBase(DS0)+EO; return EA; }
static unsigned EA_305(void) { EO=I.regs.w[IY]+I.regs.w[BP]; EA=DefaultBase(DS0)+EO; return EA; }
static unsigned EA_306(void) { EO=I.regs.w[BP]+I.regs.w[IX]; EA=DefaultBase(SS)+EO; return EA; }
static unsigned EA_307(void) { EO=I.regs.w[BW]+I.regs.w[IY]; EA=DefaultBase(DS0)+EO; return EA; }

static unsigned (*const GetEA[256])(void)={
	EA_000, EA_001, EA_002, EA_003, EA_004, EA_005, EA_006, EA_007,
	EA_000, EA_001, EA_002, EA_003, EA_004, EA_005, EA_006, EA_007,
	EA_000, EA_001, EA_002, EA_003, EA_004, EA_005, EA_006, EA_007,
	EA_000, EA_001, EA_002, EA_003, EA_004, EA_005, EA_006, EA_007,
	EA_000, EA_001, EA_002, EA_003, EA_004, EA_005, EA_006, EA_007,
	EA_000, EA_001, EA_002, EA_003, EA_004, EA_005, EA_006, EA_007,
	EA_000, EA_001, EA_002, EA_003, EA_004, EA_005, EA_006, EA_007,
	EA_000, EA_001, EA_002, EA_003, EA_004, EA_005, EA_006, EA_007,

	EA_100, EA_101, EA_102, EA_103, EA_104, EA_105, EA_106, EA_107,
	EA_100, EA_101, EA_102, EA_103, EA_104, EA_105, EA_106, EA_107,
	EA_100, EA_101, EA_102, EA_103, EA_104, EA_105, EA_106, EA_107,
	EA_100, EA_101, EA_102, EA_103, EA_104, EA_105, EA_106, EA_107,
	EA_100, EA_101, EA_102, EA_103, EA_104, EA_105, EA_106, EA_107,
	EA_100, EA_101, EA_102, EA_103, EA_104, EA_105, EA_106, EA_107,
	EA_100, EA_101, EA_102, EA_103, EA_104, EA_105, EA_106, EA_107,
	EA_100, EA_101, EA_102, EA_103, EA_104, EA_105, EA_106, EA_107,

	EA_200, EA_201, EA_202, EA_203, EA_204, EA_205, EA_206, EA_207,
	EA_200, EA_201, EA_202, EA_203, EA_204, EA_205, EA_206, EA_207,
	EA_200, EA_201, EA_202, EA_203, EA_204, EA_205, EA_206, EA_207,
	EA_200, EA_201, EA_202, EA_203, EA_204, EA_205, EA_206, EA_207,
	EA_200, EA_201, EA_202, EA_203, EA_204, EA_205, EA_206, EA_207,
	EA_200, EA_201, EA_202, EA_203, EA_204, EA_205, EA_206, EA_207,
	EA_200, EA_201, EA_202, EA_203, EA_204, EA_205, EA_206, EA_207,
	EA_200, EA_201, EA_202, EA_203, EA_204, EA_205, EA_206, EA_207,

	EA_300, EA_301, EA_302, EA_303, EA_304, EA_305, EA_306, EA_307,
	EA_300, EA_301, EA_302, EA_303, EA_304, EA_305, EA_306, EA_307,
	EA_300, EA_301, EA_302, EA_303, EA_304, EA_305, EA_306, EA_307,
	EA_300, EA_301, EA_302, EA_303, EA_304, EA_305, EA_306, EA_307,
	EA_300, EA_301, EA_302, EA_303, EA_304, EA_305, EA_306, EA_307,
	EA_300, EA_301, EA_302, EA_303, EA_304, EA_305, EA_306, EA_307,
	EA_300, EA_301, EA_302, EA_303, EA_304, EA_305, EA_306, EA_307,
	EA_300, EA_301, EA_302, EA_303, EA_304, EA_305, EA_306, EA_307
};

/* Byte registers are encoded as AL, CL, DL, BL, AH, CH, DH, BH */
#ifdef MSB_FIRST
#define BYTE_REG(r)     ((((r) & 3) << 1) | (((r) >> 2) ^ 1))
#else
#define BYTE_REG(r)     ((((r) & 3) << 1) | ((r) >> 2))
#endif

#define RegWord(ModRM)  I.regs.w[((ModRM) >> 3) & 7]
#define RegByte(ModRM)  I.regs.b[BYTE_REG(((ModRM) >> 3) & 7)]
#define RMRegWord(ModRM) I.regs.w[(ModRM) & 7]
#define RMRegByte(ModRM) I.regs.b[BYTE_REG((ModRM) & 7)]

/* Adding up two registers takes 2 cycles, but these only wait for one:
 * LEA, LDS, LES and POP */
#define EA_OVERLAP(ModRM) ((ModRM) < 0xc0 && !((ModRM) & 4))

#define GetRMWord(ModRM) \
	((ModRM) >= 0xc0 ? RMRegWord(ModRM) : ( (*GetEA[ModRM])(), ReadWord( EA ) ))

#define PutbackRMWord(ModRM,val) 			     \
{ 							     \
	if (ModRM >= 0xc0) RMRegWord(ModRM)=val; \
    else WriteWord(EA,val);  \
}

/* The second word of a far pointer, whose offset wraps within the segment */
#define GetnextRMWord ReadWord(EA-EO+((EO+2)&0xffff))

#define PutRMWord(ModRM,val)				\
{							\
	if (ModRM >= 0xc0)				\
		RMRegWord(ModRM)=val;	\
	else        						\
   {                             \
		(*GetEA[ModRM])();			\
		WriteWord( EA ,val);			\
	}						\
}

#define PutImmRMWord(ModRM) 				\
{							\
	uint16 val;					\
	if (ModRM >= 0xc0)				\
		FETCHuint16(RMRegWord(ModRM)) \
	else {						\
		(*GetEA[ModRM])();			\
		FETCHuint16(val)				\
		WriteWord( EA , val);			\
	}						\
}
	
#define GetRMByte(ModRM) \
	((ModRM) >= 0xc0 ? RMRegByte(ModRM) : ReadByte( (*GetEA[ModRM])() ))
	
#define PutRMByte(ModRM,val)				\
{							\
	if (ModRM >= 0xc0)				\
		RMRegByte(ModRM)=val;	\
	else						\
		WriteByte( (*GetEA[ModRM])() ,val); 	\
}

#define PutImmRMByte(ModRM) 				\
{							\
	if (ModRM >= 0xc0)				\
		RMRegByte(ModRM)=FETCH; 	\
	else {						\
		(*GetEA[ModRM])();			\
		WriteByte( EA , FETCH );		\
	}						\
}
	
#define PutbackRMByte(ModRM,val)			\
{							\
	if (ModRM >= 0xc0)				\
		RMRegByte(ModRM)=val;	\
	else						\
		WriteByte(EA,val);			\
}

#define DEF_br8							\
	uint32 ModRM = FETCH,src,dst;		\
	src = RegByte(ModRM);				\
    dst = GetRMByte(ModRM)
    
#define DEF_wr16						\
	uint32 ModRM = FETCH,src,dst;		\
	src = RegWord(ModRM);				\
    dst = GetRMWord(ModRM)

#define DEF_r8b							\
	uint32 ModRM = FETCH,src,dst;		\
	dst = RegByte(ModRM);				\
    src = GetRMByte(ModRM)

#define DEF_r16w						\
	uint32 ModRM = FETCH,src,dst;		\
	dst = RegWord(ModRM);				\
    src = GetRMWord(ModRM)

#define DEF_ald8						\
	uint32 src = FETCH;					\
	uint32 dst = I.regs.b[AL]

#define DEF_axd16						\
	uint32 src = FETCH; 				\
	uint32 dst = I.regs.w[AW];			\
    src += (FETCH << 8)

static uint8 parity_table[256];

static INLINE void i_real_pushf(void)
{
   uint16 compr = CompressFlags();
   PUSH(compr); 
   CLK(2);
}

static INLINE void i_real_popf(void)
{
   uint32 tmp; 
   POP(tmp); 
   ExpandFlags(tmp); 
   CLK(3);
}

/***************************************************************************/

/* Flags the manual leaves undefined are set as on the actual CPU, see
 * https://github.com/FluBBaOfWard/WSCpuTest */

/* Carry and overflow of the last 8x8 and 16x16 bit multiplication, which
 * divisions report as their own */
static uint8 MulOver8, MulOver16;

static INLINE void SetMulDivFlags(bool overflow, bool zero)
{
   I.CarryVal  = I.OverVal = overflow;
   I.AuxVal    = 0;
   I.SignVal   = 0;
   I.ZeroVal   = !zero;
   I.ParityVal = 1;
}

static uint32 Mul8(uint8 a, uint8 b, bool is_signed)
{
   uint32 ret;

   if(is_signed)
   {
      int32 res = (int8)a * (int8)b;
      MulOver8  = res != (int8)res;
      ret       = (uint16)res;
   }
   else
   {
      ret       = (uint32)a * b;
      MulOver8  = ret > 0xff;
   }

   SetMulDivFlags(MulOver8, true);
   return ret;
}

static uint32 Mul16(uint16 a, uint16 b, bool is_signed)
{
   uint32 ret;

   if(is_signed)
   {
      int32 res = (int32)(int16)a * (int16)b;
      MulOver16 = res != (int16)res;
      ret       = (uint32)res;
   }
   else
   {
      ret       = (uint32)a * b;
      MulOver16 = ret > 0xffff;
   }

   SetMulDivFlags(MulOver16, true);
   return ret;
}

/* The zero flag of a signed division that traps. num is the magnitude of the
 * dividend without its low bits; it overflowed an accumulator of 4 more bits
 * than the operand's. */
static bool DivOverflowZero(uint32 num, uint32 den, unsigned bits)
{
   uint32 k;

   if(!den)
      return !(num & ((1 << (bits + 4)) - 1) & ~((uint32)0xF << bits));

   for(k = 9; k < 16; k += 2)
      if(num == k * den || num - k * den == (16 - k) << bits)
         return true;

   return false;
}

/* Divides AW or DW:AW. These return false if the division traps. */
static bool Div8(uint8 den, bool is_signed)
{
   uint32 num = I.regs.w[AW];

   if(!is_signed)
   {
      if((num >> 8) < den)
      {
         uint32 quo = num / den;
         uint32 rem = num % den;

         SetMulDivFlags(MulOver8, !rem && (quo & 1));
         I.regs.b[AL] = quo;
         I.regs.b[AH] = rem;
         return true;
      }

      if(den)
      {
         uint32 step = (0x100 - den) << 6;
         SetMulDivFlags(MulOver8, !((num + step) & 0xffc0)
               || !((num + step * 3) & 0xffc0));
      }
      else
         SetMulDivFlags(MulOver8, !(num & 0x3fc0));
      return false;
   }
   else
   {
      uint32 anum = (num & 0x8000) ? 0x10000 - num : num;
      uint32 aden = (den & 0x80) ? 0x100 - den : den;

      if(anum < (aden << 7) || (num == 0x8000 && !den))
      {
         if(!den)
            I.regs.w[AW] = 0x0081;
         else
         {
            uint32 quo   = anum / aden;
            uint32 rem   = anum % aden;

            I.regs.b[AL] = ((num >> 8) ^ den) & 0x80 ? 0 - quo : quo;
            I.regs.b[AH] = (num & 0x8000) ? 0 - rem : rem;
         }
         I.CarryVal = I.OverVal = I.AuxVal = 0;
         SetSZPF_Byte(I.regs.b[AL]);
         return true;
      }

      SetMulDivFlags(MulOver8, DivOverflowZero(anum >> 4, aden, 8));
      return false;
   }
}

static bool Div16(uint16 den, bool is_signed)
{
   uint32 num = ((uint32)I.regs.w[DW] << 16) | I.regs.w[AW];
   uint32 quo, rem;

   if(!is_signed)
   {
      if((num >> 16) >= den)
      {
         if(den)
         {
            uint32 step = ((uint32)0x10000 - den) << 14;
            SetMulDivFlags(MulOver16, !((num + step) & 0xffffc000)
                  || !((num + step * 3) & 0xffffc000));
         }
         else
            SetMulDivFlags(MulOver16, !(num & 0x3fffc000));
         return false;
      }

      quo = num / den;
      rem = num % den;
   }
   else
   {
      uint32 anum = (num & 0x80000000) ? 0 - num : num;
      uint32 aden = (den & 0x8000) ? 0x10000 - den : den;

      if(num == 0x80000000 && !den)
      {
         quo = 0x8001;
         rem = 0;
      }
      else if(anum >= (aden << 15))
      {
         SetMulDivFlags(MulOver16, DivOverflowZero(anum >> 12, aden, 16));
         return false;
      }
      else
      {
         quo = anum / aden;
         rem = anum % aden;

         if(((num >> 16) ^ den) & 0x8000)
            quo = 0 - quo;
         if(num & 0x80000000)
            rem = 0 - rem;
      }
   }

   SetMulDivFlags(MulOver16, !rem && (quo & 1));
   I.regs.w[AW] = (uint16)quo;
   I.regs.w[DW] = (uint16)rem;
   return true;
}

/* Shifts and rotates by 0-31 bits. op is bits 3-5 of the ModRM byte. */
static INLINE uint32 ShiftRotate(uint32 op, uint32 val, unsigned count, const unsigned bits)
{
   const uint32 mask = ((uint32)1 << bits) - 1;
   unsigned rot      = count & (bits - 1);
   bool flags        = true;

   switch(op)
   {
      case 0x00: /* ROL */
         val = ((val << rot) | (val >> (bits - rot))) & mask;
         if(count)
            I.CarryVal = val & 1;
         flags = false;
         break;
      case 0x08: /* ROR */
         val = ((val >> rot) | (val << (bits - rot))) & mask;
         if(count)
            I.CarryVal = val >> (bits - 1);
         flags = false;
         break;
      case 0x10: /* RCL */
         rot  = count % (bits + 1);
         val |= (uint32)CF << bits;
         val  = (val << rot) | (val >> (bits + 1 - rot));
         I.CarryVal = (val >> bits) & 1;
         val &= mask;
         flags = false;
         break;
      case 0x18: /* RCR */
         rot  = count % (bits + 1);
         val |= (uint32)CF << bits;
         val  = (val >> rot) | (val << (bits + 1 - rot));
         I.CarryVal = (val >> bits) & 1;
         val &= mask;
         flags = false;
         break;
      case 0x20: /* SHL */
         if(count)
            I.CarryVal = ((val << count) >> bits) & 1;
         val = (val << count) & mask;
         break;
      case 0x28: /* SHR */
         if(count)
            I.CarryVal = (val >> (count - 1)) & 1;
         val >>= count;
         break;
      case 0x30: /* Undefined */
         return 0;
      default: /* SAR */
         if(val >> (bits - 1))
            val |= ~mask;
         if(count)
         {
            val        = (uint32)((int32)val >> (count - 1));
            I.CarryVal = val & 1;
            val        = (uint32)((int32)val >> 1);
         }
         val &= mask;
         break;
   }

   if(flags)
   {
      I.AuxVal = 0;
      if(bits == 8)
         SetSZPF_Byte(val);
      else
         SetSZPF_Word(val);
   }

   if(op & 0x08)
      I.OverVal = ((val >> (bits - 1)) ^ (val >> (bits - 2))) & 1;
   else
      I.OverVal = (val >> (bits - 1)) ^ CF;

   return val;
}

static uint32 Shift8(uint32 op, uint32 val, unsigned count)
{
   return ShiftRotate(op, val, count, 8);
}

static uint32 Shift16(uint32 op, uint32 val, unsigned count)
{
   return ShiftRotate(op, val, count, 16);
}

/* DAA and DAS */
static void AdjustDecimal(bool sub)
{
   uint32 old = I.regs.b[AL];
   uint32 adj = 0;
   uint32 val, diff;

   I.CarryVal = CF || old > 0x99;
   I.AuxVal   = AF || (old & 0xf) > 9;

   if(I.CarryVal)
      adj += 0x60;
   if(I.AuxVal)
      adj += 0x06;

   val          = (sub ? old - adj : old + adj) & 0xff;
   diff         = val - old;
   I.OverVal    = (val ^ old) & (val ^ diff) & 0x80;
   I.regs.b[AL] = val;
   SetSZPF_Byte(val);
}

/* AAA and AAS */
static void AdjustAscii(bool sub)
{
   bool adjust = AF || (I.regs.b[AL] & 0xf) > 9;

   if(adjust)
   {
      I.regs.b[AL] += sub ? -6 : 6;
      I.regs.b[AH] += sub ? -1 : 1;
   }
   I.regs.b[AL] &= 0xf;

   I.CarryVal  = I.AuxVal = adjust;
   I.ZeroVal   = !adjust;
   I.SignVal   = adjust ? 0 : -1;
   I.OverVal   = 0;
   I.ParityVal = 0;
}

/***************************************************************************/

void v30mz_init(uint8 (*readmem20)(uint32), void (*writemem20)(uint32,uint8), uint8 (*readport)(uint32), void (*writeport)(uint32, uint8))
{
   cpu_readmem20 = readmem20;
   cpu_writemem20 = writemem20;

   cpu_readport = readport;
   cpu_writeport = writeport;

   memset(v30mz_read_map, 0, sizeof(v30mz_read_map));
   memset(v30mz_ram_plain, 0, sizeof(v30mz_ram_plain));
}

void v30mz_reset(void)
{
   unsigned i;

   v30mz_ICount = 0;
   v30mz_budget_end = 0;

   memset(&I, 0, sizeof(I));

   I.sregs[PS] = 0xffff;

   for(i = 0; i < 256; i++)
   {
      unsigned j;
      unsigned int c = 0;

      for (j = i; j > 0; j >>= 1)
         if (j & 1) c++;

      parity_table[i] = !(c & 1);
   }

   I.ZeroVal = I.ParityVal = 1;

   prefix_base = 0;
   seg_prefix = 0;
   MulOver8 = MulOver16 = 0;
   Attention = 0;
   InHLT = 0;
}

void v30mz_int(uint32 vector, bool IgnoreIF)
{
   InHLT = false; /* This is correct!  Standby mode is always exited when there is an INT signal, regardless of whether interrupt are disabled. */
   if(I.IF || IgnoreIF)
   {
      uint32 dest_seg, dest_off;
      uint16 compr = CompressFlags();

      PUSH( compr );
      I.TF = I.IF = 0;
      Attention = 0;
      dest_off = ReadWord(vector);
      dest_seg = ReadWord(vector+2);
      PUSH(I.sregs[PS]);
      PUSH(I.pc);
      I.pc = (uint16)dest_off;
      I.sregs[PS] = (uint16)dest_seg;
      CLK(40);
      CLK_ODD;
   }
}

static void nec_interrupt(unsigned int_num)
{
   uint32 dest_seg, dest_off;

   if (int_num == -1)
      return;

   i_real_pushf();
   I.TF = I.IF = 0;	
   Attention &= ATTENTION_ARMED;

   dest_off    = ReadWord((int_num)*4);
   dest_seg    = ReadWord((int_num)*4+2);

   PUSH(I.sregs[PS]);
   PUSH(I.pc);
   I.pc        = (uint16)dest_off;
   I.sregs[PS] = (uint16)dest_seg;
   CLK(30); /* And 2 for the flags */
   CLK_ODD;
}

static bool CheckInHLT(void)
{
   if(InHLT)
   {
      WSwan_InterruptCheck();
      if(InHLT)
      {
         int32 tmp = v30mz_ICount;

         if(tmp > 0)
            CLK(tmp);
         return(1);
      }
   }

   return(0);
}


/****************************************************************************/
/*                             OPCODES                                      */
/****************************************************************************/

static INLINE void i_real_insb(void)
{
 PutMemB(DS1,I.regs.w[IY], read_port(I.regs.w[DW])); 
 I.regs.w[IY]+= -2 * I.DF + 1; 
 CLK(5); 
}

static INLINE void i_real_insw(void)
{ 
 PutMemB(DS1,I.regs.w[IY],read_port(I.regs.w[DW])); 
 PutMemB(DS1,(I.regs.w[IY]+1)&0xffff,read_port((I.regs.w[DW]+1)&0xffff)); 
 I.regs.w[IY]+= -4 * I.DF + 2; 
 CLK(5); 
}

static INLINE void i_real_outsb(void)
{ 
 write_port(I.regs.w[DW],GetMemB(DS0,I.regs.w[IX])); 
 I.regs.w[IX]+= -2 * I.DF + 1; 
 CLK(5); 
} 

static INLINE void i_real_outsw(void)
{
 write_port(I.regs.w[DW],GetMemB(DS0,I.regs.w[IX])); 
 write_port((I.regs.w[DW]+1)&0xffff,GetMemB(DS0,(I.regs.w[IX]+1)&0xffff)); 
 I.regs.w[IX]+= -4 * I.DF + 2; 
 CLK(5); 
}

static INLINE void i_real_movsb(void) 
{ 
 uint32 tmp = GetMemB(DS0,I.regs.w[IX]); 
 PutMemB(DS1,I.regs.w[IY], tmp); 
 I.regs.w[IY] += -2 * I.DF + 1; 
 I.regs.w[IX] += -2 * I.DF + 1; 
 CLK(5); 
}

static INLINE void i_real_movsw(void) 
{
 uint32 tmp = GetMemW(DS0,I.regs.w[IX]); PutMemW(DS1,I.regs.w[IY], tmp); I.regs.w[IY] += -4 * I.DF + 2; 
I.regs.w[IX] += -4 * I.DF + 2; CLK(5); 
}

static INLINE void i_real_cmpsb(void) 
{
 uint32 src = GetMemB(DS1, I.regs.w[IY]); uint32 dst = GetMemB(DS0, I.regs.w[IX]); SUBB; I.regs.w[IY] += -2 * I.DF + 1; 
I.regs.w[IX] += -2 * I.DF + 1; CLK(6); 
}

static INLINE void i_real_cmpsw(void) 
{
   uint32 src = GetMemW(DS1, I.regs.w[IY]);
   uint32 dst = GetMemW(DS0, I.regs.w[IX]);
   SUBW;
   I.regs.w[IY] += -4 * I.DF + 2; 
   I.regs.w[IX] += -4 * I.DF + 2;
   CLK(6); 
}

static INLINE void i_real_stosb(void) 
{
   PutMemB(DS1,I.regs.w[IY],I.regs.b[AL]);
   I.regs.w[IY] += -2 * I.DF + 1;
   CLK(3);  
}

static INLINE void i_real_stosw(void) 
{
   PutMemW(DS1,I.regs.w[IY],I.regs.w[AW]);
   I.regs.w[IY] += -4 * I.DF + 2;
   CLK(3);
}

static INLINE void i_real_lodsb(void) 
{
   I.regs.b[AL] = GetMemB(DS0,I.regs.w[IX]);
   I.regs.w[IX] += -2 * I.DF + 1;
   CLK(3); 
}

static INLINE void i_real_lodsw(void) 
{
   I.regs.w[AW] = GetMemW(DS0,I.regs.w[IX]);
   I.regs.w[IX] += -4 * I.DF + 2;
   CLK(3); 
}

static INLINE void i_real_scasb(void) 
{ 
   uint32 src = GetMemB(DS1, I.regs.w[IY]);
   uint32 dst = I.regs.b[AL]; SUBB;
   I.regs.w[IY] += -2 * I.DF + 1;
   CLK(4); 
}

static INLINE void i_real_scasw(void) 
{ 
   uint32 src    = GetMemW(DS1, I.regs.w[IY]);
   uint32 dst    = I.regs.w[AW];
   SUBW; 
   I.regs.w[IY] += -4 * I.DF + 2;
   CLK(4); 
}

/* Consecutive prefixes decoded before the CPU loop gets control back.
 * Bounds the work done when the program counter runs into memory that
 * holds nothing but prefix bytes. */
#define PREFIX_RUN_MAX 256

static INLINE bool IsPrefix(uint8 opcode)
{
   switch(opcode)
   {
      case 0x26:
      case 0x2e:
      case 0x36:
      case 0x3e:
      case 0xf0:
      case 0xf2:
      case 0xf3:
         return true;
   }
   return false;
}

static INLINE bool SetSegPrefix(uint8 opcode)
{
   switch(opcode)
   {
      case 0x26: prefix_base = I.sregs[DS1] << 4; break;
      case 0x2e: prefix_base = I.sregs[PS]  << 4; break;
      case 0x36: prefix_base = I.sregs[SS]  << 4; break;
      case 0x3e: prefix_base = I.sregs[DS0] << 4; break;
      default:   return false;
   }
   seg_prefix = true;
   return true;
}

#define REP_START 5

/* We put CHK_ICOUNT *after* the first iteration has completed, to match real behavior. */
/* Takes back what it costs to start over, which only an interrupt does. */
#define CHK_ICOUNT(cond) if(v30mz_ICount < 0 && (cond)) { I.pc = start; CLK(-REP_START); break; }

#define REP_STRING(func, cycles) \
   CLK(REP_START); \
   if(I.regs.w[CW]) do { func(); I.regs.w[CW]--; CLK(cycles); CHK_ICOUNT(I.regs.w[CW]); } while(I.regs.w[CW] > 0)

/* cycles are those a repetition takes longer than the instruction by itself.
 * CMPS and SCAS also stop once ZF no longer matches the prefix */
#define REP_STRING_ZF(func, cycles) \
   CLK(REP_START); \
   if(I.regs.w[CW]) do { func(); I.regs.w[CW]--; CLK(cycles); CHK_ICOUNT(I.regs.w[CW] && ZF == rep_zf); } while(I.regs.w[CW] > 0 && ZF == rep_zf)

/* start is where the first prefix is. Returns false, with nothing executed, if
 * opcode is not a string instruction. */
static bool DoRepString(uint8 opcode, int rep_zf, uint16 start)
{
   switch(opcode)
   {
      case 0x6c: REP_STRING(i_real_insb, 1);  break;
      case 0x6d: REP_STRING(i_real_insw, 1);  break;
      case 0x6e: REP_STRING(i_real_outsb, 1); break;
      case 0x6f: REP_STRING(i_real_outsw, 1); break;
      case 0xa4: REP_STRING(i_real_movsb, 2); break;
      case 0xa5: REP_STRING(i_real_movsw, 2); break;
      case 0xa6: REP_STRING_ZF(i_real_cmpsb, 4); break;
      case 0xa7: REP_STRING_ZF(i_real_cmpsw, 4); break;
      case 0xaa: REP_STRING(i_real_stosb, 3); break;
      case 0xab: REP_STRING(i_real_stosw, 3); break;
      case 0xac: REP_STRING(i_real_lodsb, 3); break;
      case 0xad: REP_STRING(i_real_lodsw, 3); break;
      case 0xae: REP_STRING_ZF(i_real_scasb, 5); break;
      case 0xaf: REP_STRING_ZF(i_real_scasw, 5); break;
      default:   return false;
   }
   return true;
}

/* Decodes a run of prefixes iteratively. Returns the opcode they apply to,
 * or -1 if there is nothing left to execute. */
static int DecodePrefixes(uint8 opcode)
{
   unsigned run;
   uint16 start = I.pc - 1;
   int rep_zf   = -1; /* Without REPNE or REPE */

   /* The last one of each kind counts */
   for(run = 1; ; run++)
   {
      if(opcode == 0xf2 || opcode == 0xf3)
         rep_zf = (opcode == 0xf3);
      else
         SetSegPrefix(opcode);
      opcode = FETCHOP;

      if(!IsPrefix(opcode))
      {
         if(rep_zf >= 0 && DoRepString(opcode, rep_zf, start))
            return -1;
         return opcode;
      }

      if(run == PREFIX_RUN_MAX)
      {
         I.pc--;
         CLK(PREFIX_RUN_MAX);
         return -1;
      }
   }
}

/* Opcode FF, and the operations of FE that do not work on bytes */
static void DoGroupFF(uint32 ModRM)
{
   uint32 tmp, tmp1;

   switch(ModRM & 0x38) {
      case 0x00: tmp=GetRMWord(ModRM); tmp1 = tmp+1; I.OverVal = (tmp==0x7fff); SetAF(tmp1,tmp,1); SetSZPF_Word(tmp1); PutbackRMWord(ModRM,(uint16)tmp1); CLKM(3,1); break; /* INC */
      case 0x08: tmp=GetRMWord(ModRM); tmp1 = tmp-1; I.OverVal = (tmp==0x8000); SetAF(tmp1,tmp,1); SetSZPF_Word(tmp1); PutbackRMWord(ModRM,(uint16)tmp1); CLKM(3,1); break; /* DEC */
      case 0x10: tmp=GetRMWord(ModRM); PUSH(I.pc);	I.pc = (uint16)tmp; CLKM(6,5); CLK_ODD; break; /* CALL */
      case 0x18: (*GetEA[ModRM])(); PUSH(I.sregs[PS]); PUSH(I.pc); I.pc = ReadWord(EA); I.sregs[PS] = GetnextRMWord; CLK(14); CLK_ODD; break; /* CALL FAR */
      case 0x20: I.pc = GetRMWord(ModRM); CLKM(6,4); CLK_ODD; break; /* JMP */
      case 0x28: (*GetEA[ModRM])(); I.pc = ReadWord(EA); I.sregs[PS] = GetnextRMWord; CLK(10); CLK_ODD; break; /* JMP FAR */
      case 0x30: tmp=GetRMWord(ModRM); PUSH(tmp); CLKM(2,1); break;
      default: /* Undefined, does nothing */
         if(ModRM < 0xc0)
            (*GetEA[ModRM])();
         CLK(1);
         break;
   }
}

/* Where the loop starts within a cache line makes up to 17% of a difference */
#if defined(__GNUC__) && (defined(__x86_64__) || defined(__i386__))
#define LOOP_ALIGN __attribute__((aligned(64)))
#else
#define LOOP_ALIGN
#endif

/* Runs instructions until the cycles are used up. They are all executed in
 * this one function, which spares a call and its register saves for each. */
static LOOP_ALIGN void RunOpcodes(void)
{
   int32 before;
   int prefixed;
   uint8 opcode;

next:
   before = v30mz_ICount;
   if(before <= 0)
      return;

   if(WSwan_InterruptPending | Attention)
   {
      if(!(Attention & ATTENTION_NO_POLL))
      {
         if(Attention & ATTENTION_ARMED)
         {
            nec_interrupt(1);
            Attention = 0;
         }
         if(!(Attention & ATTENTION_NO_IRQ))
            WSwan_InterruptCheck();
      }

      Attention = (Attention & ATTENTION_TRAP)
         ? (ATTENTION_TRAP | ATTENTION_ARMED) : 0;
   }

   opcode = FETCHOP;

#define OP(num, func_name) case num: 
#define OP_EPILOGUE break

dispatch:
   switch(opcode)
   {
      default: /* The undefined opcodes 0F, 63-67 and F1 do nothing */
         CLK(1);
         break;

         OP( 0x00, i_add_br8  ) { DEF_br8;	ADDB;	PutbackRMByte(ModRM,dst);	CLKM(3,1);	 	} OP_EPILOGUE;
         OP( 0x01, i_add_wr16 ) { DEF_wr16;	ADDW;	PutbackRMWord(ModRM,dst);	CLKM(3,1);	} OP_EPILOGUE;
         OP( 0x02, i_add_r8b  ) { DEF_r8b;	ADDB;	RegByte(ModRM)=dst;			CLKM(2,1);		} OP_EPILOGUE;
         OP( 0x03, i_add_r16w ) { DEF_r16w;	ADDW;	RegWord(ModRM)=dst;			CLKM(2,1);	} OP_EPILOGUE;
         OP( 0x04, i_add_ald8 ) { DEF_ald8;	ADDB;	I.regs.b[AL]=dst;			CLK(1);				} OP_EPILOGUE;
         OP( 0x05, i_add_axd16) { DEF_axd16;	ADDW;	I.regs.w[AW]=dst;			CLK(1);				} OP_EPILOGUE;
         OP( 0x06, i_push_ds1  ) { PUSH(I.sregs[DS1]);	CLK(2); 	} OP_EPILOGUE;
         OP( 0x07, i_pop_ds1   ) { POP(I.sregs[DS1]);	CLK(3);	} OP_EPILOGUE;

         OP( 0x08, i_or_br8   ) { DEF_br8;	ORB;	PutbackRMByte(ModRM,dst);	CLKM(3,1);		} OP_EPILOGUE;
         OP( 0x09, i_or_wr16  ) { DEF_wr16;	ORW;	PutbackRMWord(ModRM,dst);	CLKM(3,1);	} OP_EPILOGUE;
         OP( 0x0a, i_or_r8b   ) { DEF_r8b;	ORB;	RegByte(ModRM)=dst;			CLKM(2,1);		} OP_EPILOGUE;
         OP( 0x0b, i_or_r16w  ) { DEF_r16w;	ORW;	RegWord(ModRM)=dst;			CLKM(2,1);	} OP_EPILOGUE;
         OP( 0x0c, i_or_ald8  ) { DEF_ald8;	ORB;	I.regs.b[AL]=dst;			CLK(1);				} OP_EPILOGUE;
         OP( 0x0d, i_or_axd16 ) { DEF_axd16;	ORW;	I.regs.w[AW]=dst;			CLK(1);				} OP_EPILOGUE;
         OP( 0x0e, i_push_cs  ) { PUSH(I.sregs[PS]);	CLK(2);	} OP_EPILOGUE;

         OP( 0x10, i_adc_br8  ) { DEF_br8;	ADCB;	PutbackRMByte(ModRM,dst);	CLKM(3,1); 		} OP_EPILOGUE;
         OP( 0x11, i_adc_wr16 ) { DEF_wr16;	ADCW;	PutbackRMWord(ModRM,dst);	CLKM(3,1);	} OP_EPILOGUE;
         OP( 0x12, i_adc_r8b  ) { DEF_r8b;	ADCB;	RegByte(ModRM)=dst;			CLKM(2, 1); 		} OP_EPILOGUE;
         OP( 0x13, i_adc_r16w ) { DEF_r16w;	ADCW;	RegWord(ModRM)=dst;			CLKM(2, 1);	} OP_EPILOGUE;
         OP( 0x14, i_adc_ald8 ) { DEF_ald8;	ADCB;	I.regs.b[AL]=dst;			CLK(1);				} OP_EPILOGUE;
         OP( 0x15, i_adc_axd16) { DEF_axd16;	ADCW;	I.regs.w[AW]=dst;			CLK(1);				} OP_EPILOGUE;
         OP( 0x16, i_push_ss  ) { PUSH(I.sregs[SS]);		CLK(2);	} OP_EPILOGUE;
         OP( 0x17, i_pop_ss   ) { POP(I.sregs[SS]);		Attention |= ATTENTION_NO_POLL; CLK(3);	} OP_EPILOGUE;

         OP( 0x18, i_sbb_br8  ) { DEF_br8;	SBBB;	PutbackRMByte(ModRM,dst);	CLKM(3,1); 		} OP_EPILOGUE;
         OP( 0x19, i_sbb_wr16 ) { DEF_wr16;	SBBW;	PutbackRMWord(ModRM,dst);	CLKM(3,1);	} OP_EPILOGUE;
         OP( 0x1a, i_sbb_r8b  ) { DEF_r8b;	SBBB;	RegByte(ModRM)=dst;			CLKM(2,1); 		} OP_EPILOGUE;
         OP( 0x1b, i_sbb_r16w ) { DEF_r16w;	SBBW;	RegWord(ModRM)=dst;			CLKM(2,1);	} OP_EPILOGUE;
         OP( 0x1c, i_sbb_ald8 ) { DEF_ald8;	SBBB;	I.regs.b[AL]=dst;			CLK(1); 				} OP_EPILOGUE;
         OP( 0x1d, i_sbb_axd16) { DEF_axd16;	SBBW;	I.regs.w[AW]=dst;			CLK(1);	} OP_EPILOGUE;
         OP( 0x1e, i_push_ds  ) { PUSH(I.sregs[DS0]);		CLK(2);	} OP_EPILOGUE;
         OP( 0x1f, i_pop_ds   ) { POP(I.sregs[DS0]);		CLK(3);	} OP_EPILOGUE;

         OP( 0x20, i_and_br8  ) { DEF_br8;	ANDB;	PutbackRMByte(ModRM,dst);	CLKM(3,1); 		} OP_EPILOGUE;
         OP( 0x21, i_and_wr16 ) { DEF_wr16;	ANDW;	PutbackRMWord(ModRM,dst);	CLKM(3,1);	} OP_EPILOGUE;
         OP( 0x22, i_and_r8b  ) { DEF_r8b;	ANDB;	RegByte(ModRM)=dst;			CLKM(2,1);		} OP_EPILOGUE;
         OP( 0x23, i_and_r16w ) { DEF_r16w;	ANDW;	RegWord(ModRM)=dst;			CLKM(2,1);	} OP_EPILOGUE;
         OP( 0x24, i_and_ald8 ) { DEF_ald8;	ANDB;	I.regs.b[AL]=dst;			CLK(1);				} OP_EPILOGUE;
         OP( 0x25, i_and_axd16) { DEF_axd16;	ANDW;	I.regs.w[AW]=dst;			CLK(1);	} OP_EPILOGUE;
         OP( 0x27, i_daa      ) { AdjustDecimal(false);									CLK(10);	} OP_EPILOGUE;

         OP( 0x28, i_sub_br8  ) { DEF_br8;	SUBB;	PutbackRMByte(ModRM,dst);	CLKM(3,1); 		} OP_EPILOGUE;
         OP( 0x29, i_sub_wr16 ) { DEF_wr16;	SUBW;	PutbackRMWord(ModRM,dst);	CLKM(3,1);	} OP_EPILOGUE;
         OP( 0x2a, i_sub_r8b  ) { DEF_r8b;	SUBB;	RegByte(ModRM)=dst;			CLKM(2,1); 		} OP_EPILOGUE;
         OP( 0x2b, i_sub_r16w ) { DEF_r16w;	SUBW;	RegWord(ModRM)=dst;			CLKM(2,1);	} OP_EPILOGUE;
         OP( 0x2c, i_sub_ald8 ) { DEF_ald8;	SUBB;	I.regs.b[AL]=dst;			CLK(1); 	} OP_EPILOGUE;
         OP( 0x2d, i_sub_axd16) { DEF_axd16;	SUBW;	I.regs.w[AW]=dst;			CLK(1);		} OP_EPILOGUE;
         OP( 0x2f, i_das      ) { AdjustDecimal(true);						CLK(11);	} OP_EPILOGUE;

         OP( 0x30, i_xor_br8  ) { DEF_br8;	XORB;	PutbackRMByte(ModRM,dst);	CLKM(3,1);		} OP_EPILOGUE;
         OP( 0x31, i_xor_wr16 ) { DEF_wr16;	XORW;	PutbackRMWord(ModRM,dst);	CLKM(3,1);		} OP_EPILOGUE;
         OP( 0x32, i_xor_r8b  ) { DEF_r8b;	XORB;	RegByte(ModRM)=dst;			CLKM(2,1); 	} OP_EPILOGUE;
         OP( 0x33, i_xor_r16w ) { DEF_r16w;	XORW;	RegWord(ModRM)=dst;			CLKM(2,1);	} OP_EPILOGUE;
         OP( 0x34, i_xor_ald8 ) { DEF_ald8;	XORB;	I.regs.b[AL]=dst;			CLK(1); 	} OP_EPILOGUE;
         OP( 0x35, i_xor_axd16) { DEF_axd16;	XORW;	I.regs.w[AW]=dst;			CLK(1);		} OP_EPILOGUE;
         OP( 0x37, i_aaa      ) { AdjustAscii(false);						CLK(9);			} OP_EPILOGUE;

         OP( 0x38, i_cmp_br8  ) { DEF_br8;	SUBB;					CLKM(2,1); 		} OP_EPILOGUE;
         OP( 0x39, i_cmp_wr16 ) { DEF_wr16;	SUBW;					CLKM(2,1); 		} OP_EPILOGUE;
         OP( 0x3a, i_cmp_r8b  ) { DEF_r8b;	SUBB;					CLKM(2,1); 		} OP_EPILOGUE;
         OP( 0x3b, i_cmp_r16w ) { DEF_r16w;	SUBW;					CLKM(2,1); 		} OP_EPILOGUE;
         OP( 0x3c, i_cmp_ald8 ) { DEF_ald8;	SUBB;					CLK(1); 		} OP_EPILOGUE;
         OP( 0x3d, i_cmp_axd16) { DEF_axd16;	SUBW;					CLK(1);			} OP_EPILOGUE;
         OP( 0x3f, i_aas      ) { AdjustAscii(true);						CLK(9);	} OP_EPILOGUE;

         OP( 0x40, i_inc_ax  ) { IncWordReg(AW);		CLK(1);	} OP_EPILOGUE;
         OP( 0x41, i_inc_cx  ) { IncWordReg(CW);		CLK(1);	} OP_EPILOGUE;
         OP( 0x42, i_inc_dx  ) { IncWordReg(DW);		CLK(1);	} OP_EPILOGUE;
         OP( 0x43, i_inc_bx  ) { IncWordReg(BW);		CLK(1);	} OP_EPILOGUE;
         OP( 0x44, i_inc_sp  ) { IncWordReg(SP);		CLK(1);	} OP_EPILOGUE;
         OP( 0x45, i_inc_bp  ) { IncWordReg(BP);		CLK(1);	} OP_EPILOGUE;
         OP( 0x46, i_inc_si  ) { IncWordReg(IX);		CLK(1);	} OP_EPILOGUE;
         OP( 0x47, i_inc_di  ) { IncWordReg(IY);		CLK(1);	} OP_EPILOGUE;

         OP( 0x48, i_dec_ax  ) { DecWordReg(AW);		CLK(1);	} OP_EPILOGUE;
         OP( 0x49, i_dec_cx  ) { DecWordReg(CW);		CLK(1);	} OP_EPILOGUE;
         OP( 0x4a, i_dec_dx  ) { DecWordReg(DW);		CLK(1);	} OP_EPILOGUE;
         OP( 0x4b, i_dec_bx  ) { DecWordReg(BW);		CLK(1);	} OP_EPILOGUE;
         OP( 0x4c, i_dec_sp  ) { DecWordReg(SP);		CLK(1);	} OP_EPILOGUE;
         OP( 0x4d, i_dec_bp  ) { DecWordReg(BP);		CLK(1);	} OP_EPILOGUE;
         OP( 0x4e, i_dec_si  ) { DecWordReg(IX);		CLK(1);	} OP_EPILOGUE;
         OP( 0x4f, i_dec_di  ) { DecWordReg(IY);		CLK(1);	} OP_EPILOGUE;

         OP( 0x50, i_push_ax ) { PUSH(I.regs.w[AW]);	CLK(1); } OP_EPILOGUE;
         OP( 0x51, i_push_cx ) { PUSH(I.regs.w[CW]);	CLK(1); } OP_EPILOGUE;
         OP( 0x52, i_push_dx ) { PUSH(I.regs.w[DW]);	CLK(1); } OP_EPILOGUE;
         OP( 0x53, i_push_bx ) { PUSH(I.regs.w[BW]);	CLK(1); } OP_EPILOGUE;
         OP( 0x54, i_push_sp ) { PUSH(I.regs.w[SP]);	CLK(1); } OP_EPILOGUE;
         OP( 0x55, i_push_bp ) { PUSH(I.regs.w[BP]);	CLK(1); } OP_EPILOGUE;
         OP( 0x56, i_push_si ) { PUSH(I.regs.w[IX]);	CLK(1); } OP_EPILOGUE;
         OP( 0x57, i_push_di ) { PUSH(I.regs.w[IY]);	CLK(1); } OP_EPILOGUE;

         OP( 0x58, i_pop_ax  ) { POP(I.regs.w[AW]);	CLK(1); } OP_EPILOGUE;
         OP( 0x59, i_pop_cx  ) { POP(I.regs.w[CW]);	CLK(1); } OP_EPILOGUE;
         OP( 0x5a, i_pop_dx  ) { POP(I.regs.w[DW]);	CLK(1); } OP_EPILOGUE;
         OP( 0x5b, i_pop_bx  ) { POP(I.regs.w[BW]);	CLK(1); } OP_EPILOGUE;
         OP( 0x5c, i_pop_sp  ) { POP(I.regs.w[SP]);	CLK(1); } OP_EPILOGUE;
         OP( 0x5d, i_pop_bp  ) { POP(I.regs.w[BP]);	CLK(1); } OP_EPILOGUE;
         OP( 0x5e, i_pop_si  ) { POP(I.regs.w[IX]);	CLK(1); } OP_EPILOGUE;
         OP( 0x5f, i_pop_di  ) { POP(I.regs.w[IY]);	CLK(1); } OP_EPILOGUE;

         OP( 0x60, i_pusha  ) {
            unsigned tmp=I.regs.w[SP];
            PUSH(I.regs.w[AW]);
            PUSH(I.regs.w[CW]);
            PUSH(I.regs.w[DW]);
            PUSH(I.regs.w[BW]);
            PUSH(tmp);
            PUSH(I.regs.w[BP]);
            PUSH(I.regs.w[IX]);
            PUSH(I.regs.w[IY]);
            CLK(9);
         } OP_EPILOGUE;

         OP( 0x61, i_popa  ) {
            POP(I.regs.w[IY]);
            POP(I.regs.w[IX]);
            POP(I.regs.w[BP]);
            POPNOVAR();
            POP(I.regs.w[BW]);
            POP(I.regs.w[DW]);
            POP(I.regs.w[CW]);
            POP(I.regs.w[AW]);
            CLK(9);
         } OP_EPILOGUE;

         OP( 0x62, i_chkind  ) 
         {
            GetModRM;
            int16 low, high;
            int16 tmp = (int16)RegWord(ModRM);

            (*GetEA[ModRM])();
            low  = (int16)ReadWord(EA);
            high = (int16)GetnextRMWord;

            CLK(14);
            if (tmp<low || tmp>high)
            {
               CLK(7);
               nec_interrupt(5);
            }
         } OP_EPILOGUE;

         OP( 0x68, i_push_d16 ) { uint32 tmp;	FETCHuint16(tmp); PUSH(tmp);	CLK(1);	} OP_EPILOGUE;
         OP( 0x69, i_imul_d16 ) { uint32 tmp;	DEF_r16w; 	FETCHuint16(tmp); dst = Mul16(src, tmp, true); RegWord(ModRM)=(uint16)dst; CLKM(4,3); } OP_EPILOGUE;
         OP( 0x6a, i_push_d8  ) { uint32 tmp = (uint16)((int16)((int8)FETCH)); 	PUSH(tmp);	CLK(1);	} OP_EPILOGUE;
         OP( 0x6b, i_imul_d8  ) { uint32 src2; DEF_r16w; src2= (uint16)((int16)((int8)FETCH)); dst = Mul16(src, src2, true); RegWord(ModRM)=(uint16)dst; CLKM(4,3); } OP_EPILOGUE;
         OP( 0x6c, i_insb     ) { i_real_insb(); } OP_EPILOGUE;
         OP( 0x6d, i_insw     ) { i_real_insw(); } OP_EPILOGUE;
         OP( 0x6e, i_outsb    ) { i_real_outsb(); } OP_EPILOGUE;
         OP( 0x6f, i_outsw    ) { i_real_outsw(); } OP_EPILOGUE;

         OP( 0x70, i_jo      ) { JMP( FLAG_O);			CLK(1); } OP_EPILOGUE;
         OP( 0x71, i_jno     ) { JMP(!FLAG_O);			CLK(1); } OP_EPILOGUE;
         OP( 0x72, i_jc      ) { JMP( CF);			CLK(1); } OP_EPILOGUE;
         OP( 0x73, i_jnc     ) { JMP(!CF);			CLK(1); } OP_EPILOGUE;
         OP( 0x74, i_jz      ) { JMP( ZF);			CLK(1); } OP_EPILOGUE;
         OP( 0x75, i_jnz     ) { JMP(!ZF);			CLK(1); } OP_EPILOGUE;
         OP( 0x76, i_jce     ) { JMP(CF || ZF);			CLK(1); } OP_EPILOGUE;
         OP( 0x77, i_jnce    ) { JMP(!(CF || ZF));		CLK(1); } OP_EPILOGUE;
         OP( 0x78, i_js      ) { JMP( SF);			CLK(1); } OP_EPILOGUE;
         OP( 0x79, i_jns     ) { JMP(!SF);			CLK(1); } OP_EPILOGUE;
         OP( 0x7a, i_jp      ) { JMP( PF);			CLK(1); } OP_EPILOGUE;
         OP( 0x7b, i_jnp     ) { JMP(!PF);			CLK(1); } OP_EPILOGUE;
         OP( 0x7c, i_jl      ) { JMP(SF!=FLAG_O);	CLK(1); } OP_EPILOGUE;
         OP( 0x7d, i_jnl     ) { JMP(SF==FLAG_O);	CLK(1); } OP_EPILOGUE;
         OP( 0x7e, i_jle     ) { JMP((ZF)||(SF!=FLAG_O)); 	CLK(1); } OP_EPILOGUE;
         OP( 0x7f, i_jnle    ) { JMP((SF==FLAG_O)&&(!ZF));	CLK(1); } OP_EPILOGUE;

         OP( 0x80, i_80pre   ) { GetModRM; uint32 dst = GetRMByte(ModRM); uint32 src = FETCH;
            CLKM(3, 1);
            switch (ModRM & 0x38) {
               case 0x00: ADDB;			PutbackRMByte(ModRM,dst);	break;
               case 0x08: ORB;				PutbackRMByte(ModRM,dst);	break;
               case 0x10: ADCB;	PutbackRMByte(ModRM,dst);	break;
               case 0x18: SBBB;	PutbackRMByte(ModRM,dst);	break;
               case 0x20: ANDB;			PutbackRMByte(ModRM,dst);	break;
               case 0x28: SUBB;			PutbackRMByte(ModRM,dst);	break;
               case 0x30: XORB;			PutbackRMByte(ModRM,dst);	break;
               case 0x38: SUBB;			break;	/* CMP */
            }
         } OP_EPILOGUE;

         OP( 0x81, i_81pre   ) { GetModRM; uint32 dst = GetRMWord(ModRM); uint32 src = FETCH; src+= (FETCH << 8);
            CLKM(3, 1);
            switch (ModRM & 0x38) {
               case 0x00: ADDW;			PutbackRMWord(ModRM,dst);	break;
               case 0x08: ORW;				PutbackRMWord(ModRM,dst);	break;
               case 0x10: ADCW;	PutbackRMWord(ModRM,dst);	break;
               case 0x18: SBBW;	PutbackRMWord(ModRM,dst);	break;
               case 0x20: ANDW;			PutbackRMWord(ModRM,dst);	break;
               case 0x28: SUBW;			PutbackRMWord(ModRM,dst);	break;
               case 0x30: XORW;			PutbackRMWord(ModRM,dst);	break;
               case 0x38: SUBW;			break;	/* CMP */
            }
         } OP_EPILOGUE;

         OP( 0x82, i_82pre   ) { GetModRM; uint32 dst = GetRMByte(ModRM); uint32 src = (uint8)((int8)FETCH);
            CLKM(3,1);
            switch (ModRM & 0x38) {
               case 0x00: ADDB;			PutbackRMByte(ModRM,dst);	break;
               case 0x08: ORB;			PutbackRMByte(ModRM,dst);	break;
               case 0x10: ADCB;	PutbackRMByte(ModRM,dst);	break;
               case 0x18: SBBB;	PutbackRMByte(ModRM,dst);	break;
               case 0x20: ANDB;			PutbackRMByte(ModRM,dst);	break;
               case 0x28: SUBB;			PutbackRMByte(ModRM,dst);	break;
               case 0x30: XORB;			PutbackRMByte(ModRM,dst);	break;
               case 0x38: SUBB;			break;	/* CMP */
            }
         } OP_EPILOGUE;

         OP( 0x83, i_83pre   ) { GetModRM; uint32 dst = GetRMWord(ModRM); uint32 src = (uint16)((int16)((int8)FETCH));
            CLKM(3,1);
            switch (ModRM & 0x38) {
               case 0x00: ADDW;			PutbackRMWord(ModRM,dst);	break;
               case 0x08: ORW;			PutbackRMWord(ModRM,dst);	break;
               case 0x10: ADCW;	PutbackRMWord(ModRM,dst);	break;
               case 0x18: SBBW;	PutbackRMWord(ModRM,dst);	break;
               case 0x20: ANDW;			PutbackRMWord(ModRM,dst);	break;
               case 0x28: SUBW;			PutbackRMWord(ModRM,dst);	break;
               case 0x30: XORW;			PutbackRMWord(ModRM,dst);	break;
               case 0x38: SUBW;			break;	/* CMP */
            }
         } OP_EPILOGUE;

         OP( 0x84, i_test_br8  ) { DEF_br8;	ANDB;	CLKM(2,1);	} OP_EPILOGUE;
         OP( 0x85, i_test_wr16 ) { DEF_wr16;	ANDW;	CLKM(2,1);	} OP_EPILOGUE;
         OP( 0x86, i_xchg_br8  ) { DEF_br8;	RegByte(ModRM)=dst; PutbackRMByte(ModRM,src); CLKM(5,3); } OP_EPILOGUE;
         OP( 0x87, i_xchg_wr16 ) { DEF_wr16;	RegWord(ModRM)=dst; PutbackRMWord(ModRM,src); CLKM(5,3); } OP_EPILOGUE;

         OP( 0x88, i_mov_br8   ) { GetModRM; uint8 src = RegByte(ModRM); 	PutRMByte(ModRM,src); 	CLK(1);	} OP_EPILOGUE;
         OP( 0x89, i_mov_wr16  ) { GetModRM; uint16 src = RegWord(ModRM); 	PutRMWord(ModRM,src);	CLK(1); } OP_EPILOGUE;
         OP( 0x8a, i_mov_r8b   ) { GetModRM; uint8 src = GetRMByte(ModRM);	RegByte(ModRM)=src;	CLK(1);	} OP_EPILOGUE;
         OP( 0x8b, i_mov_r16w  ) { GetModRM; uint16 src = GetRMWord(ModRM);	RegWord(ModRM)=src; 	CLK(1); } OP_EPILOGUE;
         OP( 0x8c, i_mov_wsreg ) { GetModRM; PutRMWord(ModRM,I.sregs[(ModRM & 0x18) >> 3]);		CLK(1);	} OP_EPILOGUE;
         OP( 0x8d, i_lea       ) { GetModRM; (void)(*GetEA[ModRM])(); RegWord(ModRM)=EO; 	CLK(1 - EA_OVERLAP(ModRM));	} OP_EPILOGUE;
         OP( 0x8e, i_mov_sregw ) { GetModRM; uint16 src = GetRMWord(ModRM); CLKM(3,2);
            switch (ModRM & 0x18) {
               case 0x00: I.sregs[DS1] = src; break; /* mov ds1,ew */
               case 0x08: I.sregs[PS] = src; break; /* mov cs,ew */
               case 0x10: I.sregs[SS] = src; Attention |= ATTENTION_NO_POLL; break; /* mov ss,ew */
               case 0x18: I.sregs[DS0] = src; break; /* mov ds0,ew */
            }
         } OP_EPILOGUE;

         OP( 0x8f, i_popw ) { uint16 tmp; GetModRM; POP(tmp); PutRMWord(ModRM,tmp); CLKM(3 - EA_OVERLAP(ModRM),1); } OP_EPILOGUE;
         OP( 0x90, i_nop  ) { CLK(1); } OP_EPILOGUE;

         OP( 0x91, i_xchg_axcx ) { XchgAWReg(CW); CLK(3); } OP_EPILOGUE;
         OP( 0x92, i_xchg_axdx ) { XchgAWReg(DW); CLK(3); } OP_EPILOGUE;
         OP( 0x93, i_xchg_axbx ) { XchgAWReg(BW); CLK(3); } OP_EPILOGUE;
         OP( 0x94, i_xchg_axsp ) { XchgAWReg(SP); CLK(3); } OP_EPILOGUE;
         OP( 0x95, i_xchg_axbp ) { XchgAWReg(BP); CLK(3); } OP_EPILOGUE;
         OP( 0x96, i_xchg_axsi ) { XchgAWReg(IX); CLK(3); } OP_EPILOGUE;
         OP( 0x97, i_xchg_axdi ) { XchgAWReg(IY); CLK(3); } OP_EPILOGUE;

         /* AKA CVTBW */
         OP( 0x98, i_cbw       ) { I.regs.b[AH] = (I.regs.b[AL] & 0x80) ? 0xff : 0;	CLK(1);	} OP_EPILOGUE;

         /* AKA CVTWL */
         OP( 0x99, i_cwd       ) { I.regs.w[DW] = (I.regs.b[AH] & 0x80) ? 0xffff : 0;	CLK(1);	} OP_EPILOGUE;

         OP( 0x9a, i_call_far  ) { uint32 tmp, tmp2;	FETCHuint16(tmp); FETCHuint16(tmp2); PUSH(I.sregs[PS]); PUSH(I.pc); I.pc = (uint16)tmp; I.sregs[PS] = (uint16)tmp2; CLK(10); CLK_ODD; } OP_EPILOGUE;
         OP( 0x9b, i_poll      ) { CLK(10); } OP_EPILOGUE; /* POLL pin is held low, so this never waits */
         OP( 0x9c, i_pushf     ) { i_real_pushf(); } OP_EPILOGUE;
         OP( 0x9d, i_popf      ) { i_real_popf();  } OP_EPILOGUE;
         OP( 0x9e, i_sahf      ) { uint32 tmp = (CompressFlags() & 0xff00) | (I.regs.b[AH] & 0xd5); ExpandFlags(tmp); CLK(4); } OP_EPILOGUE;
         OP( 0x9f, i_lahf      ) { I.regs.b[AH] = CompressFlags() & 0xff; CLK(2); } OP_EPILOGUE;

         OP( 0xa0, i_mov_aldisp ) { uint32 addr; FETCHuint16(addr); I.regs.b[AL] = GetMemB(DS0, addr); CLK(1); } OP_EPILOGUE;
         OP( 0xa1, i_mov_axdisp ) { uint32 addr; FETCHuint16(addr); I.regs.b[AL] = GetMemB(DS0, addr); I.regs.b[AH] = GetMemB(DS0, (addr+1)&0xffff); CLK(1); } OP_EPILOGUE;
         OP( 0xa2, i_mov_dispal ) { uint32 addr; FETCHuint16(addr); PutMemB(DS0, addr, I.regs.b[AL]);  CLK(1); } OP_EPILOGUE;
         OP( 0xa3, i_mov_dispax ) { uint32 addr; FETCHuint16(addr); PutMemB(DS0, addr, I.regs.b[AL]);  PutMemB(DS0, (addr+1)&0xffff, I.regs.b[AH]); CLK(1); } OP_EPILOGUE;

         OP( 0xa4, i_movsb      ) { i_real_movsb(); } OP_EPILOGUE;
         OP( 0xa5, i_movsw      ) { i_real_movsw(); } OP_EPILOGUE;
         OP( 0xa6, i_cmpsb      ) { i_real_cmpsb(); } OP_EPILOGUE;
         OP( 0xa7, i_cmpsw      ) { i_real_cmpsw(); } OP_EPILOGUE;

         OP( 0xa8, i_test_ald8  ) { DEF_ald8;  ANDB; CLK(1); } OP_EPILOGUE;
         OP( 0xa9, i_test_axd16 ) { DEF_axd16; ANDW; CLK(1); } OP_EPILOGUE;

         OP( 0xaa, i_stosb      ) { i_real_stosb(); } OP_EPILOGUE;
         OP( 0xab, i_stosw      ) { i_real_stosw(); } OP_EPILOGUE;
         OP( 0xac, i_lodsb      ) { i_real_lodsb(); } OP_EPILOGUE;
         OP( 0xad, i_lodsw      ) { i_real_lodsw(); } OP_EPILOGUE;
         OP( 0xae, i_scasb      ) { i_real_scasb(); } OP_EPILOGUE;
         OP( 0xaf, i_scasw      ) { i_real_scasw(); } OP_EPILOGUE;

         OP( 0xb0, i_mov_ald8  ) { I.regs.b[AL] = FETCH;	CLK(1); } OP_EPILOGUE;
         OP( 0xb1, i_mov_cld8  ) { I.regs.b[CL] = FETCH; CLK(1); } OP_EPILOGUE;
         OP( 0xb2, i_mov_dld8  ) { I.regs.b[DL] = FETCH; CLK(1); } OP_EPILOGUE;
         OP( 0xb3, i_mov_bld8  ) { I.regs.b[BL] = FETCH; CLK(1); } OP_EPILOGUE;
         OP( 0xb4, i_mov_ahd8  ) { I.regs.b[AH] = FETCH; CLK(1); } OP_EPILOGUE;
         OP( 0xb5, i_mov_chd8  ) { I.regs.b[CH] = FETCH; CLK(1); } OP_EPILOGUE;
         OP( 0xb6, i_mov_dhd8  ) { I.regs.b[DH] = FETCH; CLK(1); } OP_EPILOGUE;
         OP( 0xb7, i_mov_bhd8  ) { I.regs.b[BH] = FETCH;	CLK(1); } OP_EPILOGUE;

         OP( 0xb8, i_mov_axd16 ) { I.regs.b[AL] = FETCH;	 I.regs.b[AH] = FETCH;	CLK(1); } OP_EPILOGUE;
         OP( 0xb9, i_mov_cxd16 ) { I.regs.b[CL] = FETCH;	 I.regs.b[CH] = FETCH;	CLK(1); } OP_EPILOGUE;
         OP( 0xba, i_mov_dxd16 ) { I.regs.b[DL] = FETCH;	 I.regs.b[DH] = FETCH;	CLK(1); } OP_EPILOGUE;
         OP( 0xbb, i_mov_bxd16 ) { I.regs.b[BL] = FETCH;	 I.regs.b[BH] = FETCH;	CLK(1); } OP_EPILOGUE;
         OP( 0xbc, i_mov_spd16 ) { I.regs.b[SPL] = FETCH; I.regs.b[SPH] = FETCH;	CLK(1); } OP_EPILOGUE;
         OP( 0xbd, i_mov_bpd16 ) { I.regs.b[BPL] = FETCH; I.regs.b[BPH] = FETCH; CLK(1); } OP_EPILOGUE;
         OP( 0xbe, i_mov_sid16 ) { I.regs.b[IXL] = FETCH; I.regs.b[IXH] = FETCH;	CLK(1); } OP_EPILOGUE;
         OP( 0xbf, i_mov_did16 ) { I.regs.b[IYL] = FETCH; I.regs.b[IYH] = FETCH;	CLK(1); } OP_EPILOGUE;

         OP( 0xc0, i_rotshft_bd8 ) { uint32 dst; GetModRM; dst = GetRMByte(ModRM); dst = Shift8(ModRM & 0x38, dst, FETCH & 0x1f); PutbackRMByte(ModRM,(uint8)dst); CLKM(5,3); } OP_EPILOGUE;
         OP( 0xc1, i_rotshft_wd8 ) { uint32 dst; GetModRM; dst = GetRMWord(ModRM); dst = Shift16(ModRM & 0x38, dst, FETCH & 0x1f); PutbackRMWord(ModRM,(uint16)dst); CLKM(5,3); } OP_EPILOGUE;

         OP( 0xc2, i_ret_d16  ) { uint32 count = FETCH; count += FETCH << 8; POP(I.pc); I.regs.w[SP]+=count; CLK(6); CLK_ODD; } OP_EPILOGUE;
         OP( 0xc3, i_ret      ) { POP(I.pc); CLK(6); CLK_ODD; } OP_EPILOGUE;
         OP( 0xc4, i_les_dw   ) { GetModRM; (*GetEA[ModRM])(); RegWord(ModRM) = ReadWord(EA); I.sregs[DS1] = GetnextRMWord; CLK((ModRM < 0xc0 ? 6 : 8) - EA_OVERLAP(ModRM)); } OP_EPILOGUE;
         OP( 0xc5, i_lds_dw   ) { GetModRM; (*GetEA[ModRM])(); RegWord(ModRM) = ReadWord(EA); I.sregs[DS0] = GetnextRMWord; CLK((ModRM < 0xc0 ? 6 : 8) - EA_OVERLAP(ModRM)); } OP_EPILOGUE;
         OP( 0xc6, i_mov_bd8  ) { GetModRM; PutImmRMByte(ModRM); CLK(1); } OP_EPILOGUE;
         OP( 0xc7, i_mov_wd16 ) { GetModRM; PutImmRMWord(ModRM); CLK(1); } OP_EPILOGUE;

         /* NEC calls it "PREPARE" */
         OP( 0xc8, i_enter ) {
            uint32 nb = FETCH;
            uint32 i, level, frame;

            CLK(8);
            nb += FETCH << 8;

            level = FETCH;
            level &= 0x1F; /* Only lower 5 bits are valid on V30MZ */

            PUSH(I.regs.w[BP]);
            frame = I.regs.w[SP];

            /* Copy the frame pointers that the calling frame holds */
            for (i=1;i<level;i++) {
               uint32 tmp = GetMemW(SS,(uint16)(I.regs.w[BP]-i*2));
               PUSH(tmp);
               CLK(4);
            }
            if (level) {
               PUSH(frame);
               CLK(level > 1 ? 8 : 7);
            }

            I.regs.w[BP]  = frame;
            I.regs.w[SP] -= nb;
         } OP_EPILOGUE;

         OP( 0xc9, i_leave ) {
            I.regs.w[SP]=I.regs.w[BP];
            POP(I.regs.w[BP]);
            CLK(3);
         } OP_EPILOGUE;

         OP( 0xca, i_retf_d16  ) { uint32 count = FETCH; count += FETCH << 8; POP(I.pc); POP(I.sregs[PS]); I.regs.w[SP]+=count; CLK(9); CLK_ODD; } OP_EPILOGUE;
         OP( 0xcb, i_retf      ) { POP(I.pc); POP(I.sregs[PS]); CLK(8); CLK_ODD; } OP_EPILOGUE;
         OP( 0xcc, i_int3      ) { nec_interrupt(3); CLK(9); } OP_EPILOGUE;
         OP( 0xcd, i_int       ) { nec_interrupt(FETCH); CLK(10); } OP_EPILOGUE;
         OP( 0xce, i_into      ) { if (FLAG_O) { nec_interrupt(4); CLK(13); } else CLK(6); } OP_EPILOGUE;
         OP( 0xcf, i_iret      ) { POP(I.pc); POP(I.sregs[PS]); i_real_popf(); CLK(7); CLK_ODD; } OP_EPILOGUE;

         OP( 0xd0, i_rotshft_b ) { uint32 dst; GetModRM; dst = GetRMByte(ModRM); dst = Shift8(ModRM & 0x38, dst, 1); PutbackRMByte(ModRM,(uint8)dst); CLKM(3,1); } OP_EPILOGUE;
         OP( 0xd1, i_rotshft_w ) { uint32 dst; GetModRM; dst = GetRMWord(ModRM); dst = Shift16(ModRM & 0x38, dst, 1); PutbackRMWord(ModRM,(uint16)dst); CLKM(3,1); } OP_EPILOGUE;
         OP( 0xd2, i_rotshft_bcl ) { uint32 dst; GetModRM; dst = GetRMByte(ModRM); dst = Shift8(ModRM & 0x38, dst, I.regs.b[CL] & 0x1f); PutbackRMByte(ModRM,(uint8)dst); CLKM(5,3); } OP_EPILOGUE;
         OP( 0xd3, i_rotshft_wcl ) { uint32 dst; GetModRM; dst = GetRMWord(ModRM); dst = Shift16(ModRM & 0x38, dst, I.regs.b[CL] & 0x1f); PutbackRMWord(ModRM,(uint16)dst); CLKM(5,3); } OP_EPILOGUE;

         /* Unlike other NEC CPUs, the V30MZ does not ignore the base operand */
         OP( 0xd4, i_aam    ) {
            uint8 base = FETCH;
            uint8 val  = I.regs.b[AL];

            CLK(16);
            if(base)
            {
               I.regs.b[AH] = val / base;
               I.regs.b[AL] = val % base;
               I.CarryVal   = I.OverVal = I.AuxVal = 0;
               SetSZPF_Byte(I.regs.b[AL]);
            }
            else
            {
               SetMulDivFlags(MulOver8, val < 0x40);
               nec_interrupt(0);
            }
         } OP_EPILOGUE;
         OP( 0xd5, i_aad    ) {
            uint32 src = I.regs.b[AH] * FETCH;
            uint32 dst = I.regs.b[AL];

            MulOver16  = src >= 0x8000;
            src       &= 0xff;
            ADDB;
            I.regs.w[AW] = dst;
            CLK(6);
         } OP_EPILOGUE;
         OP( 0xd6, i_setalc ) { I.regs.b[AL] = (CF)?0xff:0x00; CLK(8);  } OP_EPILOGUE;
         OP( 0xd7, i_trans  ) { uint32 dest = (I.regs.w[BW]+I.regs.b[AL])&0xffff; I.regs.b[AL] = GetMemB(DS0, dest); CLK(5); } OP_EPILOGUE;

      case 0xd8:
      case 0xd9:
      case 0xda:
      case 0xdb:
      case 0xdc:
      case 0xdd:
      case 0xde:
      case 0xdf:
         { I.pc++; CLK(1); } OP_EPILOGUE;

         OP( 0xe0, i_loopne ) { int8 disp = (int8)FETCH; I.regs.w[CW]--; if (!ZF && I.regs.w[CW]) { I.pc = (uint16)(I.pc+disp); CLK(6); CLK_ODD;  } else CLK(3); } OP_EPILOGUE;
         OP( 0xe1, i_loope  ) { int8 disp = (int8)FETCH; I.regs.w[CW]--; if ( ZF && I.regs.w[CW]) { I.pc = (uint16)(I.pc+disp); CLK(6); CLK_ODD;  } else CLK(3); } OP_EPILOGUE;
         OP( 0xe2, i_loop   ) { int8 disp = (int8)FETCH; I.regs.w[CW]--; if (I.regs.w[CW]) { I.pc = (uint16)(I.pc+disp); CLK(5); CLK_ODD;  } else CLK(2); } OP_EPILOGUE;
         OP( 0xe3, i_jcxz   ) { int8 disp = (int8)FETCH; if (I.regs.w[CW] == 0) { I.pc = (uint16)(I.pc+disp); CLK(4); CLK_ODD;  } else CLK(1); } OP_EPILOGUE;
         /* Ports are read a cycle before the instruction ends, and written at
          * its end */
         OP( 0xe4, i_inal   ) { uint8 port = FETCH; CLK(6); I.regs.b[AL] = read_port(port); CLK(1); } OP_EPILOGUE;
         OP( 0xe5, i_inax   ) { uint8 port = FETCH; CLK(6); I.regs.b[AL] = read_port(port); I.regs.b[AH] = read_port(port+1); CLK(1); } OP_EPILOGUE;
         OP( 0xe6, i_outal  ) { uint8 port = FETCH; CLK(7); write_port(port, I.regs.b[AL]); } OP_EPILOGUE;
         OP( 0xe7, i_outax  ) { uint8 port = FETCH; CLK(7); write_port(port, I.regs.b[AL]); write_port(port+1, I.regs.b[AH]); } OP_EPILOGUE;

         OP( 0xe8, i_call_d16 ) { uint32 tmp; FETCHuint16(tmp); PUSH(I.pc); I.pc = (uint16)(I.pc+(int16)tmp); CLK(5); CLK_ODD; } OP_EPILOGUE;
         OP( 0xe9, i_jmp_d16  ) { uint32 tmp; FETCHuint16(tmp); I.pc = (uint16)(I.pc+(int16)tmp); CLK(4); CLK_ODD; } OP_EPILOGUE;
         OP( 0xea, i_jmp_far  ) { uint32 tmp,tmp1; FETCHuint16(tmp); FETCHuint16(tmp1); I.sregs[PS] = (uint16)tmp1; I.pc = (uint16)tmp; CLK(7); CLK_ODD; } OP_EPILOGUE;
         OP( 0xeb, i_jmp_d8   ) { int tmp = (int)((int8)FETCH); CLK(4);I.pc = (uint16)(I.pc+tmp); CLK_ODD; } OP_EPILOGUE;

         OP( 0xec, i_inaldx   ) { CLK(4); I.regs.b[AL] = read_port(I.regs.w[DW]); CLK(1); } OP_EPILOGUE;
         OP( 0xed, i_inaxdx   ) { uint32 port = I.regs.w[DW]; CLK(4); I.regs.b[AL] = read_port(port); I.regs.b[AH] = read_port(port+1); CLK(1); } OP_EPILOGUE;

         OP( 0xee, i_outdxal  ) { CLK(5); write_port(I.regs.w[DW], I.regs.b[AL]); } OP_EPILOGUE;
         OP( 0xef, i_outdxax  ) { uint32 port = I.regs.w[DW]; CLK(5); write_port(port, I.regs.b[AL]); write_port(port+1, I.regs.b[AH]); } OP_EPILOGUE;

         /* Segment overrides, BUSLOCK, REPNE and REPE */
      case 0x26:
      case 0x2e:
      case 0x36:
      case 0x3e:
      case 0xf0:
      case 0xf2:
      case 0xf3:
         prefixed = DecodePrefixes(opcode);
         if(prefixed >= 0)
         {
            opcode = (uint8)prefixed;
            goto dispatch;
         }
         OP_EPILOGUE;

         OP( 0xf4, i_hlt ) { CLK(12); InHLT = true; CheckInHLT(); } OP_EPILOGUE;

         OP( 0xf5, i_cmc ) { I.CarryVal = !CF; CLK(4); } OP_EPILOGUE;
         OP( 0xf6, i_f6pre ) { uint32 tmp;
            GetModRM; tmp = GetRMByte(ModRM);
            switch (ModRM & 0x38) {
               case 0x00: tmp &= FETCH; I.CarryVal = I.OverVal = I.AuxVal=0; SetSZPF_Byte(tmp); CLKM(2,1); break; /* TEST */
               case 0x08:  break;
               case 0x10: PutbackRMByte(ModRM,~tmp); CLKM(3,1); break; /* NOT */

               case 0x18: { uint32 src = tmp, dst = 0; SUBB; PutbackRMByte(ModRM,(uint8)dst); } CLKM(3,1); break; /* NEG */
               case 0x20: I.regs.w[AW] = Mul8(I.regs.b[AL], tmp, false); CLKM(4,3); break; /* MULU */
               case 0x28: I.regs.w[AW] = Mul8(I.regs.b[AL], tmp, true); CLKM(4,3); break; /* MUL */
               case 0x30: if(Div8(tmp, false)) CLKM(16,15) else { CLK(17); nec_interrupt(0); } break;
               case 0x38: if(Div8(tmp, true)) CLKM(18,17) else { CLK(20); nec_interrupt(0); } break;
            }
         } OP_EPILOGUE;

         OP( 0xf7, i_f7pre   ) { uint32 tmp,tmp2;
            GetModRM; tmp = GetRMWord(ModRM);
            switch (ModRM & 0x38) {
               case 0x00: FETCHuint16(tmp2); tmp &= tmp2; I.CarryVal = I.OverVal = I.AuxVal=0; SetSZPF_Word(tmp); CLKM(2,1); break; /* TEST */
               case 0x08: break;
               case 0x10: PutbackRMWord(ModRM,~tmp); CLKM(3,1); break; /* NOT */
               case 0x18: { uint32 src = tmp, dst = 0; SUBW; PutbackRMWord(ModRM,(uint16)dst); } CLKM(3,1); break; /* NEG */
               case 0x20: tmp = Mul16(I.regs.w[AW], tmp, false); I.regs.w[AW] = tmp; I.regs.w[DW] = tmp >> 16; CLKM(4,3); break; /* MULU */
               case 0x28: tmp = Mul16(I.regs.w[AW], tmp, true); I.regs.w[AW] = tmp; I.regs.w[DW] = tmp >> 16; CLKM(4,3); break; /* MUL */
               case 0x30: if(Div16(tmp, false)) CLKM(24,23) else { CLK(17); nec_interrupt(0); } break;
               case 0x38: if(Div16(tmp, true)) CLKM(25,24) else { CLK(20); nec_interrupt(0); } break;
            }
         } OP_EPILOGUE;

         OP( 0xf8, i_clc   ) { I.CarryVal = 0;	CLK(4);	} OP_EPILOGUE;
         OP( 0xf9, i_stc   ) { I.CarryVal = 1;	CLK(4);	} OP_EPILOGUE;
         OP( 0xfa, i_di    ) { I.IF = 0;		CLK(4);	} OP_EPILOGUE;
         OP( 0xfb, i_ei    ) { SetIF(1);		CLK(4);	} OP_EPILOGUE;
         OP( 0xfc, i_cld   ) { SetDF(0);		CLK(4);	} OP_EPILOGUE;
         OP( 0xfd, i_std   ) { SetDF(1);		CLK(4);	} OP_EPILOGUE;
         OP( 0xfe, i_fepre ) { uint32 tmp, tmp1; GetModRM;
            switch(ModRM & 0x38) {
               case 0x00: tmp=GetRMByte(ModRM); tmp1 = tmp+1; I.OverVal = (tmp==0x7f); SetAF(tmp1,tmp,1); SetSZPF_Byte(tmp1); PutbackRMByte(ModRM,(uint8)tmp1); CLKM(3,1); break; /* INC */
               case 0x08: tmp=GetRMByte(ModRM); tmp1 = tmp-1; I.OverVal = (tmp==0x80); SetAF(tmp1,tmp,1); SetSZPF_Byte(tmp1); PutbackRMByte(ModRM,(uint8)tmp1); CLKM(3,1); break; /* DEC */
               default: DoGroupFF(ModRM); break;
            }
         } OP_EPILOGUE;

         OP( 0xff, i_ffpre ) { GetModRM; DoGroupFF(ModRM); } OP_EPILOGUE;
   } /* End switch statement */

   seg_prefix = false;

   /* Guarantee forward progress: a run of opcodes that consume no
    * cycles (e.g. the undefined FF /7 form after a corrupted stack)
    * would otherwise keep this loop spinning forever. */
   if(v30mz_ICount >= before)
      CLK(1);

   goto next;
} /* End func */


/*****************************************************************************/

unsigned v30mz_get_reg(int regnum)
{
	switch( regnum )
   {
      case NEC_PC:
         return I.pc;
      case NEC_SP:
         return I.regs.w[SP];
      case NEC_FLAGS:
         return CompressFlags();
      case NEC_AW:
         return I.regs.w[AW];
      case NEC_CW:
         return I.regs.w[CW];
      case NEC_DW:
         return I.regs.w[DW];
      case NEC_BW:
         return I.regs.w[BW];
      case NEC_BP:
         return I.regs.w[BP];
      case NEC_IX:
         return I.regs.w[IX];
      case NEC_IY:
         return I.regs.w[IY];
      case NEC_DS1:
         return I.sregs[DS1];
      case NEC_PS:
         return I.sregs[PS];
      case NEC_SS:
         return I.sregs[SS];
      case NEC_DS0:
         return I.sregs[DS0];
   }
	return 0;
}

void v30mz_set_reg(int regnum, unsigned val)
{
   switch( regnum )
   {
      case NEC_PC: I.pc = val; break;
      case NEC_SP: I.regs.w[SP] = val; break;
      case NEC_FLAGS: ExpandFlags(val); break;
      case NEC_AW: I.regs.w[AW] = val; break;
      case NEC_CW: I.regs.w[CW] = val; break;
      case NEC_DW: I.regs.w[DW] = val; break;
      case NEC_BW: I.regs.w[BW] = val; break;
      case NEC_BP: I.regs.w[BP] = val; break;
      case NEC_IX: I.regs.w[IX] = val; break;
      case NEC_IY: I.regs.w[IY] = val; break;
      case NEC_DS1: I.sregs[DS1] = val; break;
      case NEC_PS: I.sregs[PS] = val; break;
      case NEC_SS: I.sregs[SS] = val; break;
      case NEC_DS0: I.sregs[DS0] = val; break;
   }
}

void v30mz_execute(int cycles)
{
   v30mz_ICount     += cycles;
   v30mz_budget_end += cycles;

   if(InHLT)
   {
      WSwan_InterruptCheck();
      if(InHLT)
      {
         int32 tmp = v30mz_ICount;

         if(tmp > 0)
            CLK(tmp);

         return;
      }
   }

   RunOpcodes();
}

int v30mz_StateAction(StateMem *sm, int load, int data_only)
{
   uint16 PSW;
   int ok;

   SFORMAT StateRegs[] =
   {
      SFVARN(I.pc, "IP"),
      SFARRAY16N(I.regs.w, 8, "regs"),
      SFARRAY16N(I.sregs, 4, "sregs"),

      SFVARN(v30mz_ICount, "ICount"),
      SFVARN_BOOL(InHLT, "InHLT"),
      SFVARN(prefix_base, "prefix_base"),
      SFVARN(seg_prefix, "seg_prefix"),
      SFVARN(PSW, "PSW"),
      SFEND
   };

   /* The multiplier's flags and the state of traps go in bits of the PSW
    * that have a fixed value */
   PSW = (CompressFlags() & ~0x102a) | (MulOver8 << 3) | (MulOver16 << 5)
      | ((Attention & ATTENTION_NO_POLL) ? 0 : 0x0002)
      | ((Attention & ATTENTION_ARMED) ? 0 : 0x1000)
      | ((Attention & ATTENTION_NO_IRQ) ? 0 : 0x2000);

   ok = MDFNSS_StateAction(sm, load, data_only, StateRegs, "V30", false);

   /* States are only loaded between frames */
   if(load)
      v30mz_rewind();

   if(!ok)
      return 0;

   if(load)
   {
      ExpandFlags(PSW);
      MulOver8  = (PSW >> 3) & 1;
      MulOver16 = (PSW >> 5) & 1;
      Attention = (I.TF ? ATTENTION_TRAP : 0)
         | ((PSW & 0x0002) ? 0 : ATTENTION_NO_POLL)
         | ((PSW & 0x1000) ? 0 : ATTENTION_ARMED)
         | ((PSW & 0x2000) ? 0 : ATTENTION_NO_IRQ);
   }

   return 1;
}
