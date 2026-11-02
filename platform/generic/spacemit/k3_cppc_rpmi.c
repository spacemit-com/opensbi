/*
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2024 Ventana Micro Systems Inc.
 *
 * Authors:
 *   Subrahmanya Lingappa <slingappa@ventanamicro.com>
 *
 * Copyright (c) 2026, Spacemit
 */

#include <libfdt.h>
#include <sbi/riscv_asm.h>
#include <sbi/riscv_io.h>
#include <sbi/sbi_bitops.h>
#include <sbi/sbi_console.h>
#include <sbi/sbi_cppc.h>
#include <sbi/sbi_ecall_interface.h>
#include <sbi/sbi_scratch.h>
#include <sbi_utils/cppc/fdt_cppc.h>
#include <sbi_utils/fdt/fdt_helper.h>
#include <sbi_utils/mailbox/fdt_mailbox.h>
#include <sbi_utils/mailbox/rpmi_mailbox.h>

#define K3_CPPC_X100_REF_PERF_MHZ		2200UL
#define K3_CPPC_A100_REF_PERF_MHZ		1800UL
#define K3_CPPC_HZ_PER_MHZ		1000000UL

#define K3_APMU_BASE			0xd4282800UL
#define K3_APBS_PLL3_SWCR1		0xd4090124UL
#define K3_APBS_PLL4_SWCR1		0xd4090130UL
#define K3_APBS_PLL5_SWCR1		0xd409013cUL
#define K3_APBS_PLL8_SWCR1		0xd4090180UL

#define K3_CPPC_HARTS_PER_CLUSTER	4
#define K3_CPPC_MAX_HARTS		16
#define K3_CPPC_X100_HARTS		8

static const ulong k3_cppc_core_clk_ctrl[K3_CPPC_MAX_HARTS /
					 K3_CPPC_HARTS_PER_CLUSTER] = {
	K3_APMU_BASE + 0x38c,	/* cluster 0 */
	K3_APMU_BASE + 0x390,	/* cluster 1 */
	K3_APMU_BASE + 0x394,	/* cluster 2 */
	K3_APMU_BASE + 0x208,	/* cluster 3 */
};

static const ulong k3_cppc_pll_swcr1[] = {
	K3_APBS_PLL3_SWCR1,
	K3_APBS_PLL4_SWCR1,
	K3_APBS_PLL5_SWCR1,
	K3_APBS_PLL8_SWCR1,
};

static const u64 k3_cppc_fixed_parent[7] = {
	819200000ULL,		/* 0: pll1_d3_819p2 */
	491520000ULL,		/* 1: pll1_d5_491p52 */
	614400000ULL,		/* 2: pll1_d4_614p4 */
	1000000000ULL,		/* 3: pll2_d3 (1 GHz) */
	0ULL,			/* 4: dummy_clk */
	1228800000ULL,		/* 5: pll1_d2_1228p8 */
	1500000000ULL,		/* 6: pll2_d2 */
};

#define K3_CPPC_PLL_RATES		28

struct k3_cppc_pll_rate_tbl {
	u64 rate;
	u32 swcr1;
	u32 swcr2;
	u32 swcr3;
};

static const struct k3_cppc_pll_rate_tbl
		k3_cppc_pll_rates[K3_CPPC_PLL_RATES] = {
	{1050000000UL, 0x0b2b3000, 0x00000000, 0xa0458080},
	{1100000000UL, 0x0b2d3555, 0x00005500, 0xa0458181},
	{1150000000UL, 0x0b2f3aaa, 0x0000ab00, 0xa0458181},
	{1200000000UL, 0x0b320000, 0x00000000, 0xa0458181},
	{1250000000UL, 0x0b340555, 0x00005500, 0xa0458181},
	{1300000000UL, 0x0b360aaa, 0x0000ab00, 0xa0458282},
	{1350000000UL, 0x0b381000, 0x00000000, 0xa0458282},
	{1400000000UL, 0x0b3a1555, 0x00005500, 0xa0458282},
	{1450000000UL, 0x0b3c1aaa, 0x0000ab00, 0xa0458383},
	{1500000000UL, 0x0b3e2000, 0x00000000, 0xa0458383},
	{1550000000UL, 0x0b402555, 0x00005500, 0xa0458383},
	{1600000000UL, 0x0b422aaa, 0x0000ab00, 0xa0458484},
	{1650000000UL, 0x0b443000, 0x00000000, 0xa0458484},
	{1700000000UL, 0x0b463555, 0x00005500, 0xa0458484},
	{1750000000UL, 0x0b483aaa, 0x0000ab00, 0xa0458585},
	{1800000000UL, 0x0b4b0000, 0x00000000, 0xa0458585},
	{1850000000UL, 0x0b4d0555, 0x00005500, 0xa0458585},
	{1900000000UL, 0x0b4f0aaa, 0x0000ab00, 0xa0458686},
	{1950000000UL, 0x0b511000, 0x00000000, 0xa0458686},
	{2000000000UL, 0x0b292aaa, 0x0000ab00, 0xa0558686},
	{2050000000UL, 0x0b2a2d55, 0x00005500, 0xa0558686},
	{2100000000UL, 0x0b2b3000, 0x00000000, 0xa0558787},
	{2150000000UL, 0x0b2c32aa, 0x0000ab00, 0xa0558787},
	{2200000000UL, 0x0b2d3555, 0x00005500, 0xa0558787},
	{2250000000UL, 0x0b2e3800, 0x00000000, 0xa0558888},
	{2300000000UL, 0x0b2f3aaa, 0x0000ab00, 0xa0558888},
	{2350000000UL, 0x0b303d55, 0x00005500, 0xa0558888},
	{2400000000UL, 0x0b320000, 0x00000000, 0xa0558989},
};

static u64 k3_cppc_pll_rate(u32 pll)
{
	u32 swcr1 = readl((void *)k3_cppc_pll_swcr1[pll]);
	u32 swcr2 = readl((void *)(k3_cppc_pll_swcr1[pll] + 4)) &
							GENMASK(15, 8);
	u32 swcr3 = readl((void *)(k3_cppc_pll_swcr1[pll] + 8));
	u32 i;

	for (i = 0; i < K3_CPPC_PLL_RATES; i++) {
		if (k3_cppc_pll_rates[i].swcr1 == swcr1 &&
		    k3_cppc_pll_rates[i].swcr2 == swcr2 &&
		    k3_cppc_pll_rates[i].swcr3 == swcr3)
			return k3_cppc_pll_rates[i].rate;
	}

	return 0;
}

static u32 k3_cppc_cur_cpu_freq_mhz(void)
{
	u32 hartid = current_hartid();
	u32 cluster, reg, src, div, pll;
	u64 rate;

	if (hartid >= K3_CPPC_MAX_HARTS)
		return 0;

	cluster = hartid / K3_CPPC_HARTS_PER_CLUSTER;
	reg = readl((void *)k3_cppc_core_clk_ctrl[cluster]);
	src = reg & 0x7;
	div = (reg >> 3) & 0x7;

	if (src <= 6) {
		rate = k3_cppc_fixed_parent[src];
	} else {
		pll = cluster & ~1U;
		if ((cluster & 1) && !(reg & BIT(13)))
			pll++;

		rate = k3_cppc_pll_rate(pll);
	}

	if (!rate)
		return 0;

	if (src < 4)
		rate = (rate + div) / (div + 1);

	/* Round to the nearest */
	return (rate + K3_CPPC_HZ_PER_MHZ / 2) / K3_CPPC_HZ_PER_MHZ;
}

/* For calculating delivered performance */
static u64 k3_cppc_delivered_last_time[K3_CPPC_MAX_HARTS];
static u64 k3_cppc_delivered_acc[K3_CPPC_MAX_HARTS];

/*
 * Per hart RPMI CPPC fast channel size (bytes)
 * PASSIVE MODE:
 *	0x0: DESIRED_PERFORMANCE (4-byte)
 *	0x4: __RESERVED	(4-byte)
 * ACTIVE MODE: (not supported yet)
 *	0x0: MINIMUM PERFORMANCE (4-byte)
 *	0x4: MAXIMUM PERFORMANCE (4-byte)
 */
#define RPMI_CPPC_HART_FASTCHAN_SIZE		0x8

struct k3_rpmi_cppc {
	struct mbox_chan *chan;
	bool fc_supported;
	bool fc_db_supported;
	enum rpmi_cppc_fast_channel_db_width fc_db_width;
	enum rpmi_cppc_fast_channel_cppc_mode mode;
	ulong fc_perf_request_addr;
	ulong fc_perf_feedback_addr;
	ulong fc_db_addr;
	u64 fc_db_setmask;
	u64 fc_db_preservemask;
};

static unsigned long k3_rpmi_cppc_offset;

static struct k3_rpmi_cppc *k3_rpmi_cppc_get_pointer(u32 hartid)
{
	struct sbi_scratch *scratch;

	scratch = sbi_hartid_to_scratch(hartid);
	if (!scratch || !k3_rpmi_cppc_offset)
		return NULL;

	return sbi_scratch_offset_ptr(scratch, k3_rpmi_cppc_offset);
}

static void k3_rpmi_cppc_fc_db_trigger(struct k3_rpmi_cppc *cppc)
{
	u8 db_val_u8 = 0;
	u16 db_val_u16 = 0;
	u32 db_val_u32 = 0;
	u64 db_val_u64 = 0;

	switch (cppc->fc_db_width) {
	case RPMI_CPPC_FAST_CHANNEL_DB_WIDTH_8:
		db_val_u8 = readb((void *)cppc->fc_db_addr);
		db_val_u8 = (u8)cppc->fc_db_setmask |
				(db_val_u8 & (u8)cppc->fc_db_preservemask);

		writeb(db_val_u8, (void *)cppc->fc_db_addr);
		break;
	case RPMI_CPPC_FAST_CHANNEL_DB_WIDTH_16:
		db_val_u16 = readw((void *)cppc->fc_db_addr);
		db_val_u16 = (u16)cppc->fc_db_setmask |
				(db_val_u16 & (u16)cppc->fc_db_preservemask);

		writew(db_val_u16, (void *)cppc->fc_db_addr);
		break;
	case RPMI_CPPC_FAST_CHANNEL_DB_WIDTH_32:
		db_val_u32 = readl((void *)cppc->fc_db_addr);
		db_val_u32 = (u32)cppc->fc_db_setmask |
				(db_val_u32 & (u32)cppc->fc_db_preservemask);

		writel(db_val_u32, (void *)cppc->fc_db_addr);
		break;
	case RPMI_CPPC_FAST_CHANNEL_DB_WIDTH_64:
#if __riscv_xlen != 32
		db_val_u64 = readq((void *)cppc->fc_db_addr);
		db_val_u64 = cppc->fc_db_setmask |
				(db_val_u64 & cppc->fc_db_preservemask);

		writeq(db_val_u64, (void *)cppc->fc_db_addr);
#else
		db_val_u64 = readl((void *)(cppc->fc_db_addr + 4));
		db_val_u64 <<= 32;
		db_val_u64 |= readl((void *)cppc->fc_db_addr);
		db_val_u64 = cppc->fc_db_setmask |
				(db_val_u64 & cppc->fc_db_preservemask);
		writel(db_val_u64, (void *)cppc->fc_db_addr);
		writel(db_val_u64 >> 32, (void *)(cppc->fc_db_addr + 4));
#endif
		break;
	default:
		break;
	}
}

static int k3_rpmi_cppc_read(unsigned long reg, u64 *val)
{
	int rc = SBI_SUCCESS;
	struct rpmi_cppc_read_reg_req req;
	struct rpmi_cppc_read_reg_resp resp;
	struct k3_rpmi_cppc *cppc;
	u32 hartid, freq_mhz, ref_perf_mhz;
	u64 now;

	switch (reg) {
	case SBI_CPPC_REFERENCE_CTR:
		*val = csr_read(CSR_TIME);
		return SBI_SUCCESS;
	case SBI_CPPC_DELIVERED_CTR:
		hartid = current_hartid();
		freq_mhz = k3_cppc_cur_cpu_freq_mhz();
		if (!freq_mhz)
			return SBI_EFAIL;

		now = csr_read(CSR_TIME);
		ref_perf_mhz = hartid < K3_CPPC_X100_HARTS ?
			K3_CPPC_X100_REF_PERF_MHZ : K3_CPPC_A100_REF_PERF_MHZ;
		k3_cppc_delivered_acc[hartid] +=
			(now - k3_cppc_delivered_last_time[hartid]) *
					freq_mhz / ref_perf_mhz;
		k3_cppc_delivered_last_time[hartid] = now;
		*val = k3_cppc_delivered_acc[hartid];
		return SBI_SUCCESS;
	default:
		break;
	}

	req.hart_id = current_hartid();
	req.reg_id = reg;
	cppc = k3_rpmi_cppc_get_pointer(req.hart_id);

	if (!cppc) {
		sbi_printf("%s: retrieve cppc pointer failed\n", __func__);
		return SBI_ENOSYS;
	}

	rc = rpmi_normal_request_with_status(
			cppc->chan, RPMI_CPPC_SRV_READ_REG,
			&req, rpmi_u32_count(req), rpmi_u32_count(req),
			&resp, rpmi_u32_count(resp), rpmi_u32_count(resp));
	if (rc)
		return rc;

#if __riscv_xlen == 32
	*val = resp.data_lo;
#else
	*val = (u64)resp.data_hi << 32 | resp.data_lo;
#endif
	return rc;
}

static int k3_rpmi_cppc_write(unsigned long reg, u64 val)
{
	int rc = SBI_SUCCESS;
	u32 hart_id = current_hartid();
	struct rpmi_cppc_write_reg_req req;
	struct rpmi_cppc_write_reg_resp resp;
	struct k3_rpmi_cppc *cppc = k3_rpmi_cppc_get_pointer(hart_id);

	if (!cppc) {
		sbi_printf("%s: retrieve cppc pointer failed\n", __func__);
		return SBI_ENOSYS;
	}

	if (reg != SBI_CPPC_DESIRED_PERF || !cppc->fc_supported) {
		req.hart_id = hart_id;
		req.reg_id = reg;
		req.data_lo = val & 0xFFFFFFFF;
		req.data_hi = val >> 32;

		rc = rpmi_normal_request_with_status(
			cppc->chan, RPMI_CPPC_SRV_WRITE_REG,
			&req, rpmi_u32_count(req), rpmi_u32_count(req),
			&resp, rpmi_u32_count(resp), rpmi_u32_count(resp));
	} else {
		/* use fast path writes for desired_perf in passive mode */
		writel((u32)val, (void *)cppc->fc_perf_request_addr);

		if (cppc->fc_db_supported)
			k3_rpmi_cppc_fc_db_trigger(cppc);
	}

	return rc;
}

static int k3_rpmi_cppc_probe(unsigned long reg)
{
	int rc;
	struct k3_rpmi_cppc *cppc;
	struct rpmi_cppc_probe_resp resp;
	struct rpmi_cppc_probe_req req;

	req.hart_id = current_hartid();
	req.reg_id = reg;

	cppc = k3_rpmi_cppc_get_pointer(req.hart_id);
	if (!cppc)
		return SBI_ENOSYS;

	rc = rpmi_normal_request_with_status(
		cppc->chan, RPMI_CPPC_SRV_PROBE_REG,
		&req, rpmi_u32_count(req), rpmi_u32_count(req),
		&resp, rpmi_u32_count(resp), rpmi_u32_count(resp));
	if (rc)
		return rc;

	return resp.reg_len;
}

static struct sbi_cppc_device k3_sbi_rpmi_cppc = {
	.name		= "k3-rpmi-cppc",
	.cppc_read	= k3_rpmi_cppc_read,
	.cppc_write	= k3_rpmi_cppc_write,
	.cppc_probe	= k3_rpmi_cppc_probe,
};

static int k3_rpmi_cppc_update_hart_scratch(struct mbox_chan *chan)
{
	int rc, i;
	bool fc_supported = false;
	bool fc_db_supported = false;
	struct rpmi_cppc_hart_list_req req;
	struct rpmi_cppc_hart_list_resp resp;
	struct rpmi_cppc_get_fastchan_offset_req hfreq;
	struct rpmi_cppc_get_fastchan_offset_resp hfresp;
	struct rpmi_cppc_get_fastchan_region_resp fresp;
	enum rpmi_cppc_fast_channel_db_width fc_db_width = 0;
	enum rpmi_cppc_fast_channel_cppc_mode cppc_mode = 0;
	struct k3_rpmi_cppc *cppc;
	unsigned long fc_region_addr = 0;
	unsigned long fc_region_size = 0;
	unsigned long fc_db_addr = 0;
	u64 fc_db_setmask = 0;
	u64 fc_db_preservemask = 0;

	rc = rpmi_normal_request_with_status(
		chan, RPMI_CPPC_SRV_GET_FAST_CHANNEL_REGION,
		NULL, 0, 0,
		&fresp, rpmi_u32_count(fresp), rpmi_u32_count(fresp));
	if (rc && rc != SBI_ENOTSUPP)
		return rc;

	/* At this point fast channel availability is confirmed */
	fc_supported = (rc != SBI_ENOTSUPP)? true : false;

	/* If fast channel is supported, add the fast channel
	 * region in root domain as MMIO RW. And, get the doorbell
	 * information from the response */
	if (fc_supported) {
#if __riscv_xlen == 32
		fc_region_addr = fresp.region_addr_lo;
		fc_region_size = fresp.region_size_lo;
		fc_db_addr = fresp.db_addr_lo;
#else
		fc_region_addr = (ulong)fresp.region_addr_hi << 32 |
							fresp.region_addr_lo;
		fc_region_size = (ulong)fresp.region_size_hi << 32 |
							fresp.region_size_lo;
		fc_db_addr = (ulong)fresp.db_addr_hi << 32 | fresp.db_addr_lo;

#endif
		rc = sbi_domain_root_add_memrange(fc_region_addr,
					fc_region_size,
					RPMI_CPPC_HART_FASTCHAN_SIZE,
					(SBI_DOMAIN_MEMREGION_MMIO |
					SBI_DOMAIN_MEMREGION_M_READABLE |
					SBI_DOMAIN_MEMREGION_M_WRITABLE));
		if (rc)
			return rc;

		cppc_mode = (fresp.flags & RPMI_CPPC_FAST_CHANNEL_CPPC_MODE_MASK) >>
					RPMI_CPPC_FAST_CHANNEL_CPPC_MODE_POS;
		fc_db_supported = fresp.flags &
				RPMI_CPPC_FAST_CHANNEL_FLAGS_DB_SUPPORTED;
		fc_db_width = (fresp.flags &
				RPMI_CPPC_FAST_CHANNEL_FLAGS_DB_WIDTH_MASK) >>
				RPMI_CPPC_FAST_CHANNEL_FLAGS_DB_WIDTH_POS;
		fc_db_setmask = (u64)fresp.db_setmask_hi << 32 |
						fresp.db_setmask_lo;
		fc_db_preservemask = (u64)fresp.db_preservemask_hi << 32 |
						fresp.db_preservemask_lo;
	}

	/* Get the hart list and depending on the fast channel support
	 * initialize the per hart cppc structure */
	req.start_index = 0;
	do {
		rc = rpmi_normal_request_with_status(
			chan, RPMI_CPPC_SRV_GET_HART_LIST,
			&req, rpmi_u32_count(req), rpmi_u32_count(req),
			&resp, rpmi_u32_count(resp), rpmi_u32_count(resp));
		if (rc)
			return rc;

		/* For each returned harts, get their fastchan offset and
		 * complete the initialization of per hart cppc structure */
		for (i = 0; i < resp.returned; i++) {
			cppc = k3_rpmi_cppc_get_pointer(resp.hartid[i]);
			if (!cppc)
				return SBI_ENOSYS;

			cppc->chan = chan;
			cppc->mode = cppc_mode;
			cppc->fc_supported = fc_supported;

			if (fc_supported) {
				hfreq.hart_id = resp.hartid[i];
				rc = rpmi_normal_request_with_status(
						chan,
						RPMI_CPPC_SRV_GET_FAST_CHANNEL_OFFSET,
						&hfreq,
						rpmi_u32_count(hfreq),
						rpmi_u32_count(hfreq),
						&hfresp,
						rpmi_u32_count(hfresp),
						rpmi_u32_count(hfresp));
				if (rc)
					continue;

#if __riscv_xlen == 32
				cppc->fc_perf_request_addr = fc_region_addr +
							hfresp.fc_perf_request_offset_lo;
				cppc->fc_perf_feedback_addr = fc_region_addr +
							hfresp.fc_perf_feedback_offset_lo;
#else
				cppc->fc_perf_request_addr = fc_region_addr +
					((ulong)hfresp.fc_perf_request_offset_hi << 32 |
					hfresp.fc_perf_request_offset_lo);

				cppc->fc_perf_feedback_addr = fc_region_addr +
					((ulong)hfresp.fc_perf_feedback_offset_hi << 32 |
					hfresp.fc_perf_feedback_offset_lo);
#endif
				cppc->fc_db_supported = fc_db_supported;
				cppc->fc_db_addr = fc_db_addr;
				cppc->fc_db_width = fc_db_width;

				cppc->fc_db_setmask = fc_db_setmask;
				cppc->fc_db_preservemask = fc_db_preservemask;
			}
			else {
				cppc->fc_perf_request_addr = 0;
				cppc->fc_perf_feedback_addr = 0;
				cppc->fc_db_supported = 0;
				cppc->fc_db_addr = 0;
				cppc->fc_db_width = 0;
				cppc->fc_db_setmask = 0;
				cppc->fc_db_preservemask = 0;
			}
		}
		req.start_index += resp.returned;
	} while (resp.remaining);

	return 0;
}

static int k3_rpmi_cppc_cold_init(const void *fdt, int nodeoff,
				  const struct fdt_match *match)
{
	int rc;
	struct mbox_chan *chan;

	if (!k3_rpmi_cppc_offset) {
		k3_rpmi_cppc_offset =
			sbi_scratch_alloc_type_offset(struct k3_rpmi_cppc);
		if (!k3_rpmi_cppc_offset)
			return SBI_ENOMEM;
	}

	/*
	 * If channel request failed then other end does not support
	 * CPPC service group so do nothing.
	 */
	rc = fdt_mailbox_request_chan(fdt, nodeoff, 0, &chan);
	if (rc)
		return SBI_ENODEV;

	/* Update per-HART scratch space */
	rc = k3_rpmi_cppc_update_hart_scratch(chan);
	if (rc)
		return rc;

	sbi_cppc_set_device(&k3_sbi_rpmi_cppc);

	return 0;
}

static const struct fdt_match k3_rpmi_cppc_match[] = {
	{ .compatible = "riscv,rpmi-cppc" },
	{},
};

const struct fdt_driver spacemit_k3_cppc_rpmi = {
	.match_table = k3_rpmi_cppc_match,
	.init = k3_rpmi_cppc_cold_init,
	.experimental = true,
};
