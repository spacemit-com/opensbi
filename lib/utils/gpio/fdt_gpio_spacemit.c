/*
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <libfdt.h>
#include <sbi/riscv_barrier.h>
#include <sbi/riscv_io.h>
#include <sbi/sbi_error.h>
#include <sbi/sbi_scratch.h>
#include <sbi_utils/fdt/fdt_helper.h>
#include <sbi_utils/gpio/fdt_gpio_spacemit.h>
#include <sbi_utils/gpio/gpio_spacemit.h>
#include <sbi_utils/irqchip/aplic.h>

#define SPACEMIT_GPIO_BANK_PINS	32U
#define SPACEMIT_GPIO_MAX_BANKS	(SPACEMIT_GPIO_MAX_PINS / SPACEMIT_GPIO_BANK_PINS)
#define SPACEMIT_GPIO_GRER	0x10	/* set rising edge enable */
#define SPACEMIT_GPIO_GFER	0x14	/* set falling edge enable */
#define SPACEMIT_GPIO_GEDR	0x18	/* edge detect status, W1C */
#define SPACEMIT_GPIO_GCRER	0x28	/* clear rising edge enable */
#define SPACEMIT_GPIO_GCFER	0x30	/* clear falling edge enable */
#define SPACEMIT_GPIO_GAPMASK	0x34	/* per-bank interrupt mask */

static const u32 spacemit_gpio_bank_offsets[SPACEMIT_GPIO_MAX_BANKS] = {
	0x0, 0x40, 0x80, 0x100,
};

static struct spacemit_gpio_resources spacemit_resources;
static bool spacemit_resources_valid;

static int spacemit_gpio_check_mmio_size(u64 size, u32 num_pins)
{
	u32 banks = (num_pins + SPACEMIT_GPIO_BANK_PINS - 1) /
		    SPACEMIT_GPIO_BANK_PINS;
	u32 bank;

	if (SPACEMIT_GPIO_MAX_BANKS < banks)
		return SBI_EINVAL;
	for (bank = 0; bank < banks; bank++) {
		if (size < spacemit_gpio_bank_offsets[bank] +
			    SPACEMIT_GPIO_GAPMASK + sizeof(u32))
			return SBI_EINVAL;
	}
	return SBI_OK;
}

static int spacemit_gpio_parse_node(const void *fdt, int nodeoff)
{
	const fdt32_t *prop;
	struct aplic_data aplic;
	u64 addr, size;
	u32 num_pins, irq_source;
	int len, aplic_nodeoff, pinctrl_nodeoff, rc;

	if (!fdt || nodeoff < 0)
		return SBI_EINVAL;
	if (spacemit_resources_valid)
		return SBI_OK;

	rc = fdt_get_node_addr_size(fdt, nodeoff, 0, &addr, &size);
	if (rc || !addr || !size || addr + size < addr)
		return SBI_EINVAL;

	prop = fdt_getprop(fdt, nodeoff, "gpio-count", &len);
	if (!prop || len != sizeof(*prop))
		return SBI_EINVAL;
	num_pins = fdt32_to_cpu(*prop);
	if (!num_pins || SPACEMIT_GPIO_MAX_PINS < num_pins)
		return SBI_EINVAL;
	if (spacemit_gpio_check_mmio_size(size, num_pins))
		return SBI_EINVAL;

	/* The pinctrl phandle marks this firmware DT as dispatcher-aware;
	 * it must be present and resolve to a node. */
	prop = fdt_getprop(fdt, nodeoff, "spacemit,pinctrl", &len);
	if (!prop || len != sizeof(*prop))
		return SBI_EINVAL;
	pinctrl_nodeoff = fdt_node_offset_by_phandle(fdt, fdt32_to_cpu(*prop));
	if (pinctrl_nodeoff < 0)
		return SBI_EINVAL;

	prop = fdt_getprop(fdt, nodeoff, "interrupts", &len);
	if (!prop || len != 2 * (int)sizeof(*prop))
		return SBI_EINVAL;
	irq_source = fdt32_to_cpu(prop[0]);
	if (!irq_source)
		return SBI_EINVAL;

	/* The interrupt parent must be the M-mode APLIC the source
	 * belongs to. */
	prop = fdt_getprop(fdt, nodeoff, "interrupt-parent", &len);
	if (!prop || len != sizeof(*prop))
		return SBI_EINVAL;
	aplic_nodeoff = fdt_node_offset_by_phandle(fdt, fdt32_to_cpu(*prop));
	if (aplic_nodeoff < 0 ||
	    fdt_node_check_compatible(fdt, aplic_nodeoff, "riscv,aplic"))
		return SBI_EINVAL;
	prop = fdt_getprop(fdt, aplic_nodeoff, "#interrupt-cells", &len);
	if (!prop || len != sizeof(*prop) || fdt32_to_cpu(*prop) != 2)
		return SBI_EINVAL;
	rc = fdt_parse_aplic_node(fdt, aplic_nodeoff, &aplic);
	if (rc || !aplic.targets_mmode || irq_source > aplic.num_source)
		return SBI_EINVAL;

	spacemit_resources.gpio_addr = addr;
	spacemit_resources.num_pins = num_pins;
	spacemit_resources.irq_source = irq_source;
	mb();
	spacemit_resources_valid = true;

	return SBI_OK;
}

int fdt_gpio_spacemit_parse(const void *fdt)
{
	int nodeoff, len;

	if (!fdt)
		return SBI_EINVAL;
	nodeoff = fdt_node_offset_by_compatible(fdt, -1, "spacemit,k3-gpio");
	if (nodeoff < 0 ||
	    !fdt_getprop(fdt, nodeoff, "spacemit,pinctrl", &len))
		return SBI_ENODEV;
	if (len != sizeof(fdt32_t))
		return SBI_EINVAL;

	return spacemit_gpio_parse_node(fdt, nodeoff);
}

const struct spacemit_gpio_resources *fdt_gpio_spacemit_resources(void)
{
	return spacemit_resources_valid ? &spacemit_resources : NULL;
}

static void *spacemit_gpio_reg(u32 pin, u32 offset)
{
	u32 bank = pin / SPACEMIT_GPIO_BANK_PINS;

	if (!spacemit_resources_valid || pin >= spacemit_resources.num_pins ||
	    bank >= SPACEMIT_GPIO_MAX_BANKS)
		return NULL;

	return (void *)(spacemit_resources.gpio_addr +
			spacemit_gpio_bank_offsets[bank] + offset);
}

static u32 spacemit_gpio_bit(u32 pin)
{
	return BIT(pin % SPACEMIT_GPIO_BANK_PINS);
}

u32 fdt_gpio_spacemit_irq_pending(u32 bank)
{
	if (!spacemit_resources_valid || bank >= SPACEMIT_GPIO_MAX_BANKS ||
	    bank * SPACEMIT_GPIO_BANK_PINS >= spacemit_resources.num_pins)
		return 0;

	return readl((void *)(spacemit_resources.gpio_addr +
			spacemit_gpio_bank_offsets[bank] + SPACEMIT_GPIO_GEDR));
}

int fdt_gpio_spacemit_irq_set_type(u32 pin, u32 type)
{
	void *grer = spacemit_gpio_reg(pin, SPACEMIT_GPIO_GRER);
	u32 bit = spacemit_gpio_bit(pin);

	if (!grer || type > GPIO_IRQ_BOTH)
		return SBI_EINVAL;
	writel(bit, spacemit_gpio_reg(pin, SPACEMIT_GPIO_GCRER));
	writel(bit, spacemit_gpio_reg(pin, SPACEMIT_GPIO_GCFER));
	if (type == GPIO_IRQ_RISING || type == GPIO_IRQ_BOTH)
		writel(bit, grer);
	if (type == GPIO_IRQ_FALLING || type == GPIO_IRQ_BOTH)
		writel(bit, spacemit_gpio_reg(pin, SPACEMIT_GPIO_GFER));
	mb();
	return SBI_OK;
}

int fdt_gpio_spacemit_irq_mask(u32 pin)
{
	void *gapmask = spacemit_gpio_reg(pin, SPACEMIT_GPIO_GAPMASK);
	u32 bit = spacemit_gpio_bit(pin);

	if (!gapmask)
		return SBI_EINVAL;
	writel(bit, spacemit_gpio_reg(pin, SPACEMIT_GPIO_GEDR));
	mb();
	writel(readl(gapmask) & ~bit, gapmask);
	mb();
	return SBI_OK;
}

int fdt_gpio_spacemit_irq_unmask(u32 pin, u32 type)
{
	void *gapmask = spacemit_gpio_reg(pin, SPACEMIT_GPIO_GAPMASK);
	u32 bit = spacemit_gpio_bit(pin);
	int rc;

	if (!gapmask)
		return SBI_EINVAL;
	writel(bit, spacemit_gpio_reg(pin, SPACEMIT_GPIO_GEDR));
	mb();
	rc = fdt_gpio_spacemit_irq_set_type(pin, type);
	if (rc)
		return rc;
	writel(readl(gapmask) | bit, gapmask);
	mb();
	return SBI_OK;
}

int fdt_gpio_spacemit_irq_ack(u32 pin)
{
	void *gedr = spacemit_gpio_reg(pin, SPACEMIT_GPIO_GEDR);

	if (!gedr)
		return SBI_EINVAL;
	writel(spacemit_gpio_bit(pin), gedr);
	mb();
	return SBI_OK;
}
