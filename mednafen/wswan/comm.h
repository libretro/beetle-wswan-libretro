#ifndef __WSWAN_COMM_H
#define __WSWAN_COMM_H

#include "../mednafen-types.h"
#include <libretro.h>

#include "../state.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Lines of 256 cycles in every retro_run while the link port is attached,
 * which is a frame at the default LCDVtotal */
#define COMM_SPAN_LINES 159

/* Attaches the port if the frontend hosts a link bus for this instance */
bool Comm_LinkAttach(retro_environment_t environ_cb);
void Comm_LinkDetach(void);
bool Comm_LinkAttached(void);

/* Around the lines of a retro_run while attached */
void Comm_LinkFrameStart(void);
void Comm_LinkFrameEnd(void);

/* Runs the CPU, in step with the other end of the cable if there is one */
void Comm_Execute(int cycles);

void Comm_UpdateInterrupts(void);
void Comm_Reset(void);
void Comm_Process(void);
uint8 Comm_Read(uint8 A);
void Comm_Write(uint8 A, uint8 V);
int Comm_StateAction(StateMem *sm, int load, int data_only);

#ifdef __cplusplus
}
#endif

#endif
