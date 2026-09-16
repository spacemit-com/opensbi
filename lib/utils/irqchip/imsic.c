/*
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2021 Western Digital Corporation or its affiliates.
 * Copyright (c) 2022 Ventana Micro Systems Inc.
 *
 * Authors:
 *   Anup Patel <anup.patel@wdc.com>
 */

#include <sbi/riscv_asm.h>
#include <sbi/riscv_io.h>
#include <sbi/riscv_encoding.h>
#include <sbi/sbi_console.h>
#include <sbi/sbi_csr_detect.h>
#include <sbi/sbi_domain.h>
#include <sbi/sbi_ipi.h>
#include <sbi/sbi_irqchip.h>
#include <sbi/sbi_error.h>
#include <sbi/sbi_hart.h>
#include <sbi/sbi_scratch.h>
#include <sbi_utils/irqchip/imsic.h>

#define IMSIC_MMIO_PAGE_LE		0x00
#define IMSIC_MMIO_PAGE_BE		0x04

#define IMSIC_MIN_ID			63
#define IMSIC_MAX_ID			2047

#define IMSIC_EIDELIVERY		0x70

#define IMSIC_EITHRESHOLD		0x72

#define IMSIC_TOPEI			0x76
#define IMSIC_TOPEI_ID_SHIFT		16
#define IMSIC_TOPEI_ID_MASK		0x7ff
#define IMSIC_TOPEI_PRIO_MASK		0x7ff

#define IMSIC_EIP0			0x80

#define IMSIC_EIP63			0xbf

#define IMSIC_EIPx_BITS			32

#define IMSIC_EIE0			0xc0

#define IMSIC_EIE63			0xff

#define IMSIC_EIEx_BITS			32

#define IMSIC_DISABLE_EIDELIVERY	0
#define IMSIC_ENABLE_EIDELIVERY		1
#define IMSIC_DISABLE_EITHRESHOLD	1
#define IMSIC_ENABLE_EITHRESHOLD	0

#define IMSIC_IPI_ID			1

/* External interrupt identities a platform may register a handler for. */
#define IMSIC_EXT_IRQ_MAX		16

static void (*imsic_ext_irq_handlers[IMSIC_EXT_IRQ_MAX])(void) = {
	[IMSIC_IPI_ID] = sbi_ipi_process,
};

#define imsic_csr_write(__c, __v)	\
do { \
	csr_write(CSR_MISELECT, __c); \
	csr_write(CSR_MIREG, __v); \
} while (0)

#define imsic_csr_read(__c)	\
({ \
	unsigned long __v; \
	csr_write(CSR_MISELECT, __c); \
	__v = csr_read(CSR_MIREG); \
	__v; \
})

#define imsic_csr_set(__c, __v)		\
do { \
	csr_write(CSR_MISELECT, __c); \
	csr_set(CSR_MIREG, __v); \
} while (0)

#define imsic_csr_clear(__c, __v)	\
do { \
	csr_write(CSR_MISELECT, __c); \
	csr_clear(CSR_MIREG, __v); \
} while (0)

static unsigned long imsic_ptr_offset;

#define imsic_get_hart_data_ptr(__scratch)				\
	sbi_scratch_read_type((__scratch), void *, imsic_ptr_offset)

#define imsic_set_hart_data_ptr(__scratch, __imsic)			\
	sbi_scratch_write_type((__scratch), void *, imsic_ptr_offset, (__imsic))

static unsigned long imsic_file_offset;

#define imsic_get_hart_file(__scratch)					\
	sbi_scratch_read_type((__scratch), long, imsic_file_offset)

#define imsic_set_hart_file(__scratch, __file)				\
	sbi_scratch_write_type((__scratch), long, imsic_file_offset, (__file))

static unsigned long imsic_sfile_offset;
#define imsic_get_hart_sfile(__scratch)					\
	sbi_scratch_read_type((__scratch), long, imsic_sfile_offset)
#define imsic_set_hart_sfile(__scratch, __base)				\
	sbi_scratch_write_type((__scratch), long, imsic_sfile_offset, (__base))

static unsigned long imsic_sfile_num_ids_offset;
#define imsic_get_hart_sfile_num_ids(__scratch)				\
	sbi_scratch_read_type((__scratch), long, imsic_sfile_num_ids_offset)
#define imsic_set_hart_sfile_num_ids(__scratch, __num_ids)		\
	sbi_scratch_write_type((__scratch), long,			\
			       imsic_sfile_num_ids_offset, (__num_ids))

/* Record the target HART S-file base of a S-mode IMSIC topology. */
static int imsic_map_hartid_to_sfile(u32 hartid, struct imsic_data *imsic,
				     int file)
{
	struct sbi_scratch *scratch;
	struct imsic_regs *regs;
	unsigned long aperture, reloff;
	int reg_idx;

	if (!imsic || !imsic_sfile_offset || !imsic_sfile_num_ids_offset ||
	    file < 0)
		return SBI_EINVAL;

	scratch = sbi_hartid_to_scratch(hartid);
	if (!scratch)
		return 0;

	/*
	 * Per-Guest aperture is (1 << guest_index_bits) pages. If the
	 * shift/multiply wraps, aperture becomes zero and the overflow
	 * division below would divide by zero. imsic_data_check() still
	 * admits guest_index_bits == BITS_PER_LONG - IMSIC_MMIO_PAGE_SHIFT,
	 * which already wraps, so enforce the strict bound here.
	 */
	if (imsic->guest_index_bits >= BITS_PER_LONG - IMSIC_MMIO_PAGE_SHIFT)
		return SBI_EINVAL;
	aperture = (1UL << imsic->guest_index_bits) * IMSIC_MMIO_PAGE_SZ;
	if ((unsigned long)file > (~0UL / aperture))
		return SBI_EINVAL;
	reloff = file * aperture;
	for (reg_idx = 0; reg_idx < IMSIC_MAX_REGS; reg_idx++) {
		regs = &imsic->regs[reg_idx];
		if (!regs->size || regs->size > reloff)
			break;
		reloff -= regs->size;
	}
	if (reg_idx >= IMSIC_MAX_REGS || !regs->size || reloff >= regs->size ||
	    regs->addr > ~0UL - reloff)
		return SBI_EINVAL;

	imsic_set_hart_sfile(scratch, regs->addr + reloff);
	imsic_set_hart_sfile_num_ids(scratch, imsic->num_ids);
	return 0;
}

int imsic_map_hartid_to_data(u32 hartid, struct imsic_data *imsic, int file)
{
	struct sbi_scratch *scratch;

	if (imsic && !imsic->targets_mmode)
		return imsic_map_hartid_to_sfile(hartid, imsic, file);

	if (!imsic || !imsic->targets_mmode)
		return SBI_EINVAL;

	/*
	 * We don't need to fail if scratch pointer is not available
	 * because we might be dealing with hartid of a HART disabled
	 * in device tree. For HARTs disabled in device tree, the
	 * imsic_get_data() and imsic_get_target_file() will anyway
	 * fail.
	 */
	scratch = sbi_hartid_to_scratch(hartid);
	if (!scratch)
		return 0;

	imsic_set_hart_data_ptr(scratch, imsic);
	imsic_set_hart_file(scratch, file);
	return 0;
}

struct imsic_data *imsic_get_data(u32 hartindex)
{
	struct sbi_scratch *scratch;

	if (!imsic_ptr_offset)
		return NULL;

	scratch = sbi_hartindex_to_scratch(hartindex);
	if (!scratch)
		return NULL;

	return imsic_get_hart_data_ptr(scratch);
}

int imsic_get_target_file(u32 hartindex)
{
	struct sbi_scratch *scratch;

	if (!imsic_file_offset)
		return SBI_ENOENT;

	scratch = sbi_hartindex_to_scratch(hartindex);
	if (!scratch)
		return SBI_ENOENT;

	return imsic_get_hart_file(scratch);
}

static int imsic_external_irqfn(void)
{
	ulong mirq;

	while ((mirq = csr_swap(CSR_MTOPEI, 0))) {
		mirq = ((mirq >> IMSIC_TOPEI_ID_SHIFT) & IMSIC_TOPEI_ID_MASK);

		if (mirq < IMSIC_EXT_IRQ_MAX && imsic_ext_irq_handlers[mirq])
			imsic_ext_irq_handlers[mirq]();
		else
			sbi_printf("%s: unhandled IRQ%d\n",
				   __func__, (u32)mirq);
	}

	return 0;
}

static void imsic_ipi_send(u32 hart_index)
{
	unsigned long reloff;
	struct imsic_regs *regs;
	struct imsic_data *data;
	struct sbi_scratch *scratch;
	int file;

	scratch = sbi_hartindex_to_scratch(hart_index);
	if (!scratch)
		return;

	data = imsic_get_hart_data_ptr(scratch);
	file = imsic_get_hart_file(scratch);
	if (!data || !data->targets_mmode)
		return;

	regs = &data->regs[0];
	reloff = file * (1UL << data->guest_index_bits) * IMSIC_MMIO_PAGE_SZ;
	while (regs->size && (regs->size <= reloff)) {
		reloff -= regs->size;
		regs++;
	}

	if (regs->size && (reloff < regs->size))
		writel_relaxed(IMSIC_IPI_ID,
			(void *)(regs->addr + reloff + IMSIC_MMIO_PAGE_LE));
}

static struct sbi_ipi_device imsic_ipi_device = {
	.name		= "aia-imsic",
	.ipi_send	= imsic_ipi_send
};

static void imsic_local_eix_update(unsigned long base_id,
				   unsigned long num_id, bool pend, bool val)
{
	unsigned long i, isel, ireg;
	unsigned long id = base_id, last_id = base_id + num_id;

	while (id < last_id) {
		isel = id / __riscv_xlen;
		isel *= __riscv_xlen / IMSIC_EIPx_BITS;
		isel += (pend) ? IMSIC_EIP0 : IMSIC_EIE0;

		ireg = 0;
		for (i = id & (__riscv_xlen - 1);
		     (id < last_id) && (i < __riscv_xlen); i++) {
			ireg |= BIT(i);
			id++;
		}

		if (val)
			imsic_csr_set(isel, ireg);
		else
			imsic_csr_clear(isel, ireg);
	}
}

void imsic_local_irqchip_init(void)
{
	struct sbi_trap_info trap = { 0 };

	/*
	 * This function is expected to be called from:
	 * 1) nascent_init() platform callback which is called
	 *    very early on each HART in boot-up path and and
	 *    HSM resume path.
	 * 2) irqchip_init() platform callback which is called
	 *    in boot-up path.
	 */

	/* If Smaia not available then do nothing */
	csr_read_allowed(CSR_MTOPI, &trap);
	if (trap.cause)
		return;

	/* Setup threshold to allow all enabled interrupts */
	imsic_csr_write(IMSIC_EITHRESHOLD, IMSIC_ENABLE_EITHRESHOLD);

	/* Enable interrupt delivery */
	imsic_csr_write(IMSIC_EIDELIVERY, IMSIC_ENABLE_EIDELIVERY);

	/* Enable IPI */
	imsic_local_eix_update(IMSIC_IPI_ID, 1, false, true);
}

static int imsic_warm_irqchip_init(struct sbi_irqchip_device *dev)
{
	struct imsic_data *imsic = imsic_get_data(current_hartindex());

	/* Sanity checks */
	if (!imsic || !imsic->targets_mmode)
		return SBI_EINVAL;

	/* Disable all interrupts */
	imsic_local_eix_update(1, imsic->num_ids, false, false);

	/* Clear IPI pending */
	imsic_local_eix_update(IMSIC_IPI_ID, 1, true, false);

	/* Local IMSIC initialization */
	imsic_local_irqchip_init();

	return 0;
}

int imsic_data_check(struct imsic_data *imsic)
{
	u32 i, tmp;
	unsigned long base_addr, addr, mask;

	/* Sanity checks */
	if (!imsic ||
	    (imsic->num_ids < IMSIC_MIN_ID) ||
	    (IMSIC_MAX_ID < imsic->num_ids))
		return SBI_EINVAL;

	tmp = BITS_PER_LONG - IMSIC_MMIO_PAGE_SHIFT;
	if (tmp < imsic->guest_index_bits)
		return SBI_EINVAL;

	tmp = BITS_PER_LONG - IMSIC_MMIO_PAGE_SHIFT -
	      imsic->guest_index_bits;
	if (tmp < imsic->hart_index_bits)
		return SBI_EINVAL;

	tmp = BITS_PER_LONG - IMSIC_MMIO_PAGE_SHIFT -
	      imsic->guest_index_bits - imsic->hart_index_bits;
	if (tmp < imsic->group_index_bits)
		return SBI_EINVAL;

	tmp = IMSIC_MMIO_PAGE_SHIFT + imsic->guest_index_bits +
	      imsic->hart_index_bits;
	if (imsic->group_index_shift < tmp)
		return SBI_EINVAL;
	tmp = imsic->group_index_bits + imsic->group_index_shift - 1;
	if (tmp >= BITS_PER_LONG)
		return SBI_EINVAL;

	/*
	 * Number of interrupt identities should be 1 less than
	 * multiple of 63
	 */
	if ((imsic->num_ids & IMSIC_MIN_ID) != IMSIC_MIN_ID)
		return SBI_EINVAL;

	/* We should have at least one regset */
	if (!imsic->regs[0].size)
		return SBI_EINVAL;

	/* Match patter of each regset */
	base_addr = imsic->regs[0].addr;
	base_addr &= ~((1UL << (imsic->guest_index_bits +
				 imsic->hart_index_bits +
				 IMSIC_MMIO_PAGE_SHIFT)) - 1);
	base_addr &= ~(((1UL << imsic->group_index_bits) - 1) <<
			imsic->group_index_shift);
	for (i = 0; i < IMSIC_MAX_REGS && imsic->regs[i].size; i++) {
		mask = (1UL << imsic->guest_index_bits) * IMSIC_MMIO_PAGE_SZ;
		mask -= 1UL;
		if (imsic->regs[i].size & mask)
			return SBI_EINVAL;

		addr = imsic->regs[i].addr;
		addr &= ~((1UL << (imsic->guest_index_bits +
					 imsic->hart_index_bits +
					 IMSIC_MMIO_PAGE_SHIFT)) - 1);
		addr &= ~(((1UL << imsic->group_index_bits) - 1) <<
				imsic->group_index_shift);
		if (base_addr != addr)
			return SBI_EINVAL;
	}

	return 0;
}

static struct sbi_irqchip_device imsic_device = {
	.warm_init	= imsic_warm_irqchip_init,
	.irq_handle	= imsic_external_irqfn,
};

int imsic_cold_irqchip_init(struct imsic_data *imsic)
{
	int i, rc;

	/* Sanity checks */
	rc = imsic_data_check(imsic);
	if (rc)
		return rc;

	if (!imsic->targets_mmode) {
		/* Only record the per-HART S-file mapping; the S-mode
		 * IMSIC itself belongs to the payload. */
		if (!imsic_sfile_offset) {
			imsic_sfile_offset = sbi_scratch_alloc_type_offset(long);
			if (!imsic_sfile_offset)
				return SBI_ENOMEM;
		}
		if (!imsic_sfile_num_ids_offset) {
			imsic_sfile_num_ids_offset =
					sbi_scratch_alloc_type_offset(long);
			if (!imsic_sfile_num_ids_offset)
				return SBI_ENOMEM;
		}
		return 0;
	}

	/* Allocate scratch space pointer */
	if (!imsic_ptr_offset) {
		imsic_ptr_offset = sbi_scratch_alloc_type_offset(void *);
		if (!imsic_ptr_offset)
			return SBI_ENOMEM;
	}

	/* Allocate scratch space file */
	if (!imsic_file_offset) {
		imsic_file_offset = sbi_scratch_alloc_type_offset(long);
		if (!imsic_file_offset)
			return SBI_ENOMEM;
	}

	/* Add IMSIC regions to the root domain */
	for (i = 0; i < IMSIC_MAX_REGS && imsic->regs[i].size; i++) {
		rc = sbi_domain_root_add_memrange(imsic->regs[i].addr,
						  imsic->regs[i].size,
						  IMSIC_MMIO_PAGE_SZ,
						  SBI_DOMAIN_MEMREGION_MMIO |
						  SBI_DOMAIN_MEMREGION_M_READABLE |
						  SBI_DOMAIN_MEMREGION_M_WRITABLE);
		if (rc)
			return rc;
	}

	/* Register irqchip device */
	sbi_irqchip_add_device(&imsic_device);

	/* Register IPI device */
	sbi_ipi_set_device(&imsic_ipi_device);

	return 0;
}

static int imsic_irq_send_validate(u32 hartid, u32 eiid,
				   unsigned long *out_sfile_base)
{
	struct sbi_scratch *scratch;
	unsigned long sfile_base, sfile_num_ids;

	/*
	 * No S-mode IMSIC topology was parsed at cold init: the injection
	 * backend is not available at all, which is distinct from a bad
	 * target parameter below.
	 */
	if (!imsic_sfile_offset || !imsic_sfile_num_ids_offset)
		return SBI_ENOTSUPP;

	if (!sbi_hartid_valid(hartid))
		return SBI_EINVAL;

	scratch = sbi_hartid_to_scratch(hartid);
	if (!scratch)
		return SBI_EINVAL;

	/* Target HART must have an initialized, page-aligned S-file */
	sfile_num_ids = imsic_get_hart_sfile_num_ids(scratch);
	sfile_base = imsic_get_hart_sfile(scratch);
	if (!sfile_num_ids || !sfile_base ||
	    (sfile_base & (IMSIC_MMIO_PAGE_SZ - 1)) || eiid == 0 ||
	    sfile_num_ids < eiid)
		return SBI_EINVAL;

	if (out_sfile_base)
		*out_sfile_base = sfile_base;

	return SBI_OK;
}

int imsic_irq_send(u32 hartid, u32 eiid)
{
	unsigned long sfile_base;
	int rc;

	rc = imsic_irq_send_validate(hartid, eiid, &sfile_base);
	if (rc)
		return rc;

	writel_relaxed(eiid, (void *)sfile_base);
	return SBI_OK;
}

int imsic_irq_send_check(u32 hartid, u32 eiid)
{
	return imsic_irq_send_validate(hartid, eiid, NULL);
}

int imsic_register_ext_irq(u32 eiid, void (*handler)(void))
{
	struct imsic_data *imsic = imsic_get_data(current_hartindex());

	if (!handler || !eiid || eiid >= IMSIC_EXT_IRQ_MAX)
		return SBI_EINVAL;
	if (!imsic || imsic->num_ids < eiid)
		return SBI_EINVAL;
	/* Several HARTs may register the same handler. */
	if (imsic_ext_irq_handlers[eiid] &&
	    imsic_ext_irq_handlers[eiid] != handler)
		return SBI_EALREADY;

	imsic_ext_irq_handlers[eiid] = handler;

	/* Clear a stale pending bit, then enable the EIID on this HART. */
	imsic_local_eix_update(eiid, 1, true, false);
	imsic_local_eix_update(eiid, 1, false, true);

	return SBI_OK;
}
