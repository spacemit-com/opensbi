/*
 * SPDX-License-Identifier: BSD-2-Clause
 */

#ifndef __GPIO_SPACEMIT_H__
#define __GPIO_SPACEMIT_H__

#include <sbi/sbi_types.h>

enum gpio_irq_type {
	GPIO_IRQ_NONE = 0,
	GPIO_IRQ_RISING = 1,
	GPIO_IRQ_FALLING = 2,
	GPIO_IRQ_BOTH = 3,
};

#if defined(CONFIG_PLATFORM_GPIO_DISPATCHER)

#define GPIO_SPACEMIT_DISPATCH_EIID	2U

/* Vendor SBI FIDs of the M-mode GPIO interrupt dispatcher. */
enum gpio_sbi_fid {
	GPIO_SBI_REGISTER_ROUTE		= 0x100, /* a0=pin a1=hartid a2=eiid a3=type */
	GPIO_SBI_UNREGISTER_ROUTE	= 0x101, /* a0=pin */
	GPIO_SBI_UPDATE_ROUTE		= 0x103, /* a0=pin a1=hartid a2=eiid */
};

/* Register a live route to the target HART S-mode EIID. */
int gpio_spacemit_register_route(u32 pin, u16 hartid, u16 eiid, u32 type);
/* Retarget a live route; the pin stays configured. */
int gpio_spacemit_update_route(u32 pin, u16 hartid, u16 eiid);
int gpio_spacemit_unregister_route(u32 pin);
/* Demux pending GPIO edges and inject the registered synthetic MSIs. */
void gpio_spacemit_handle_irq(void);

#endif

#endif
