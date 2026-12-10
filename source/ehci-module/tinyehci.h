#ifndef _TINYEHCI_H_
#define _TINYEHCI_H_

#include "types.h"

/* The port of a client that never sends SET_PORT (EHCI_Init) */
extern u32 ums_default_port;

/* Prototypes */
s32 EHCI_Init(void);
s32 EHCI_Loop(void);

#endif
