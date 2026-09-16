/*
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <sbi/riscv_asm.h>
#include <sbi/riscv_barrier.h>
#include <sbi/riscv_encoding.h>
#include <sbi/riscv_locks.h>
#include <sbi/sbi_bitops.h>
#include <sbi/sbi_error.h>
#include <sbi/sbi_hart.h>
#include <sbi_utils/gpio/fdt_gpio_spacemit.h>
#include <sbi_utils/gpio/gpio_spacemit.h>
#include <sbi_utils/irqchip/aplic.h>
#include <sbi_utils/irqchip/imsic.h>

#define GPIO_CONTROLLER_MAX_BANKS	(SPACEMIT_GPIO_MAX_PINS / 32U)

/* HART that receives the aggregated GPIO IRQ from the APLIC. */
#define GPIO_APLIC_TARGET_HART		0

/* A zero EIID marks a free slot; registration rejects EIID 0. */
struct gpio_irq_route {
	u16 hartid;
	u16 eiid;
};

static struct gpio_irq_route gpio_routes[SPACEMIT_GPIO_MAX_PINS];
static spinlock_t gpio_lock = SPIN_LOCK_INITIALIZER;
static u32 gpio_active_routes;

/* Protect route state and GPIO interrupt registers from the M-mode handler. */
static unsigned long gpio_lock_irqsave(void)
{
	unsigned long flags = csr_read_clear(CSR_MIE, MIP_MEIP);

	spin_lock(&gpio_lock);
	return flags;
}

static void gpio_unlock_irqrestore(unsigned long flags)
{
	spin_unlock(&gpio_lock);
	csr_write(CSR_MIE, flags);
}

/* Enable the IRQ source when the first live route is created. Caller holds lock. */
static int gpio_source_acquire_locked(u32 irq_source)
{
	int rc;

	if (gpio_active_routes) {
		gpio_active_routes++;
		return SBI_OK;
	}

	rc = aplic_source_enable(irq_source);
	if (rc)
		return rc;

	gpio_active_routes = 1;
	return SBI_OK;
}

/* Disable the IRQ source when the last live route is removed. Caller holds lock. */
static int gpio_source_release_locked(u32 irq_source)
{
	int rc;

	if (!gpio_active_routes)
		return SBI_EINVAL;
	if (gpio_active_routes == 1) {
		rc = aplic_source_disable(irq_source);
		if (rc)
			return rc;
	}

	gpio_active_routes--;
	return SBI_OK;
}

void gpio_spacemit_handle_irq(void)
{
	const struct spacemit_gpio_resources *resources =
		fdt_gpio_spacemit_resources();
	unsigned long flags;
	u32 bank, pending[GPIO_CONTROLLER_MAX_BANKS];

	if (!resources)
		return;

	/* Snapshot and demux in bank and ascending pin order. */
	for (bank = 0; bank < GPIO_CONTROLLER_MAX_BANKS; bank++)
		pending[bank] = fdt_gpio_spacemit_irq_pending(bank);

	for (bank = 0; bank < GPIO_CONTROLLER_MAX_BANKS; bank++) {
		u32 bit_index;

		for (bit_index = 0; bit_index < 32; bit_index++) {
			u32 bit = BIT(bit_index);
			u32 pin = bank * 32 + bit_index;
			struct gpio_irq_route route;

			if (!(pending[bank] & bit))
				continue;
			flags = gpio_lock_irqsave();
			route = gpio_routes[pin];
			if (!route.eiid)
				/* Drain pending state for an unregistered pin. */
				fdt_gpio_spacemit_irq_mask(pin);
			/* Ack exactly this pin before issuing its synthetic MSI. */
			fdt_gpio_spacemit_irq_ack(pin);
			if (route.eiid)
				imsic_irq_send(route.hartid, route.eiid);
			gpio_unlock_irqrestore(flags);
		}
	}
}

int gpio_spacemit_register_route(u32 pin, u16 hartid, u16 eiid, u32 type)
{
	const struct spacemit_gpio_resources *resources =
		fdt_gpio_spacemit_resources();
	struct gpio_irq_route *route;
	unsigned long flags;
	u32 index;
	int rc;

	if (!resources)
		return SBI_ENODEV;
	if (pin >= resources->num_pins || type == GPIO_IRQ_NONE ||
	    type > GPIO_IRQ_BOTH || !eiid)
		return SBI_EINVAL;
	/* Validate the target before publishing so a rejected route does
	 * not occupy the pin. */
	rc = imsic_irq_send_check(hartid, eiid);
	if (rc)
		return rc;

	flags = gpio_lock_irqsave();
	route = &gpio_routes[pin];
	if (route->eiid) {
		gpio_unlock_irqrestore(flags);
		return SBI_EALREADY;
	}
	for (index = 0; index < SPACEMIT_GPIO_MAX_PINS; index++) {
		if (gpio_routes[index].hartid == hartid &&
		    gpio_routes[index].eiid == eiid) {
			gpio_unlock_irqrestore(flags);
			return SBI_EALREADY;
		}
	}

	/* Configure the pin before publishing it or enabling the aggregated IRQ source. */
	rc = fdt_gpio_spacemit_irq_mask(pin);
	if (!rc)
		rc = fdt_gpio_spacemit_irq_unmask(pin, type);
	/* The APLIC source is programmed once, when the first route appears. */
	if (!rc && !gpio_active_routes)
		rc = aplic_source_configure_msi(resources->irq_source,
						GPIO_APLIC_TARGET_HART,
						GPIO_SPACEMIT_DISPATCH_EIID);
	if (!rc)
		rc = gpio_source_acquire_locked(resources->irq_source);
	if (rc) {
		fdt_gpio_spacemit_irq_mask(pin);
		fdt_gpio_spacemit_irq_set_type(pin, GPIO_IRQ_NONE);
		gpio_unlock_irqrestore(flags);
		return rc;
	}

	route->hartid = hartid;
	mb();
	/* Publishing the EIID marks the route live. */
	route->eiid = eiid;
	gpio_unlock_irqrestore(flags);

	return SBI_OK;
}

int gpio_spacemit_update_route(u32 pin, u16 hartid, u16 eiid)
{
	const struct spacemit_gpio_resources *resources =
		fdt_gpio_spacemit_resources();
	struct gpio_irq_route *route;
	unsigned long flags;
	u32 index;
	int rc;

	if (!resources)
		return SBI_ENODEV;
	if (pin >= resources->num_pins || !eiid)
		return SBI_EINVAL;
	/* Validate the new target before publishing it. */
	rc = imsic_irq_send_check(hartid, eiid);
	if (rc)
		return rc;

	flags = gpio_lock_irqsave();
	route = &gpio_routes[pin];
	if (!route->eiid) {
		gpio_unlock_irqrestore(flags);
		return SBI_EINVALID_STATE;
	}
	for (index = 0; index < SPACEMIT_GPIO_MAX_PINS; index++) {
		if (index == pin)
			continue;
		if (gpio_routes[index].hartid == hartid &&
		    gpio_routes[index].eiid == eiid) {
			gpio_unlock_irqrestore(flags);
			return SBI_EALREADY;
		}
	}

	/*
	 * The pin stays configured and the aggregated source stays enabled;
	 * only the injection target changes.
	 */
	route->hartid = hartid;
	mb();
	route->eiid = eiid;
	gpio_unlock_irqrestore(flags);

	return SBI_OK;
}

int gpio_spacemit_unregister_route(u32 pin)
{
	const struct spacemit_gpio_resources *resources =
		fdt_gpio_spacemit_resources();
	struct gpio_irq_route *route;
	unsigned long flags;
	int rc = SBI_OK;

	if (!resources)
		return SBI_ENODEV;
	if (pin >= resources->num_pins)
		return SBI_EINVAL;
	flags = gpio_lock_irqsave();
	route = &gpio_routes[pin];
	if (!route->eiid) {
		gpio_unlock_irqrestore(flags);
		return SBI_EINVALID_STATE;
	}

	/* Mask and tear down hardware before invalidating the route. */
	rc = fdt_gpio_spacemit_irq_mask(pin);
	if (!rc)
		rc = fdt_gpio_spacemit_irq_set_type(pin, GPIO_IRQ_NONE);
	if (!rc)
		rc = gpio_source_release_locked(resources->irq_source);
	if (!rc) {
		route->hartid = 0;
		route->eiid = 0;
	}
	gpio_unlock_irqrestore(flags);

	return rc;
}
