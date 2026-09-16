/*
 * SPDX-License-Identifier: BSD-2-Clause
 */

#ifndef __FDT_GPIO_SPACEMIT_H__
#define __FDT_GPIO_SPACEMIT_H__

#include <sbi/sbi_types.h>

#define SPACEMIT_GPIO_MAX_PINS	128U

struct spacemit_gpio_resources {
	unsigned long gpio_addr;
	u32 num_pins;
	u32 irq_source;
};

/* Parse the firmware-DT K3 GPIO node and its dispatcher resources.
 * Returns SBI_ENODEV when the dispatcher node is absent and SBI_EINVAL
 * when it is malformed; on success resources become valid. */
int fdt_gpio_spacemit_parse(const void *fdt);
const struct spacemit_gpio_resources *fdt_gpio_spacemit_resources(void);
u32 fdt_gpio_spacemit_irq_pending(u32 bank);
int fdt_gpio_spacemit_irq_set_type(u32 pin, u32 type);
/* Mask: clear GAPMASK and flush the latched edge; edge enables stay armed. */
int fdt_gpio_spacemit_irq_mask(u32 pin);
/* Unmask: flush the latched edge, re-arm edge enables for type and set
 * GAPMASK. */
int fdt_gpio_spacemit_irq_unmask(u32 pin, u32 type);
/* Ack: write-one-to-clear the latched edge. */
int fdt_gpio_spacemit_irq_ack(u32 pin);

#endif
