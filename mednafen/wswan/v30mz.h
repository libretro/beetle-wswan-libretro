#ifndef __V30MZ_H_
#define __V30MZ_H_

#include <boolean.h>

enum
{
	NEC_PC=1,
   NEC_AW,
   NEC_CW,
   NEC_DW,
   NEC_BW,
   NEC_SP,
   NEC_BP,
   NEC_IX,
   NEC_IY,
	NEC_FLAGS,
   NEC_DS1,
   NEC_PS,
   NEC_SS,
   NEC_DS0
};

#ifdef __cplusplus
extern "C" {
#endif

/* Public variables */
extern MDFN_HIDDEN int32 v30mz_ICount;

/* Public functions */
void v30mz_execute(int cycles);
unsigned v30mz_get_reg(int regnum);


/* Cycles run since v30mz_rewind(), kept as the end of the cycles handed out,
 * of which v30mz_ICount are left. That is negative by what the last instruction
 * or a stall took beyond them. */
extern MDFN_HIDDEN uint32 v30mz_budget_end;
#define v30mz_timestamp (v30mz_budget_end - (uint32)v30mz_ICount)

/* More than an instruction takes, so it must be a stall. The rest of the
 * system does not get ahead of the cycles handed out during one. */
#define v30mz_stalled     (v30mz_ICount < -256)
#define v30mz_system_time (v30mz_stalled ? v30mz_budget_end : v30mz_timestamp)
#define v30mz_rewind()    (v30mz_epoch += v30mz_system_time, \
      v30mz_budget_end = v30mz_stalled ? 0 : (uint32)v30mz_ICount)

/* The same clock, but it is never rewound. Wraps around. */
extern MDFN_HIDDEN uint32 v30mz_epoch;
#define v30mz_clock (v30mz_epoch + v30mz_system_time)

/* Keeps the CPU from running for a number of cycles */
#define v30mz_stall(cycles) (v30mz_ICount -= (cycles))

/* Lends the CPU direct read access to 64KB banks. Reads from a bank left
 * NULL go through readmem20. v30mz_init() clears the map. */
extern MDFN_HIDDEN const uint8 *v30mz_read_map[16];

/* Lends the CPU direct write access to the 64KB of RAM at address 0, for the
 * 64-byte blocks marked plain. Other writes go through writemem20.
 * v30mz_init() clears the marks. */
extern MDFN_HIDDEN uint8 *v30mz_ram;
extern MDFN_HIDDEN uint8 v30mz_ram_plain[1024];

void v30mz_init(uint8 (*readmem20)(uint32), void (*writemem20)(uint32,uint8), uint8 (*readport)(uint32), void (*writeport)(uint32, uint8));
void v30mz_set_reg(int, unsigned);
void v30mz_reset(void);
void v30mz_int(uint32 vector, bool IgnoreIF);
int v30mz_StateAction(StateMem *sm, int load, int data_only);

#ifdef __cplusplus
}
#endif

#endif
