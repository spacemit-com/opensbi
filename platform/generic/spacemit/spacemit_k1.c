/*
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2022 Spacemit.
 */

#include <libfdt.h>
#include <platform_override.h>
#include <sbi/riscv_asm.h>
#include <sbi/riscv_encoding.h>
#include <sbi/riscv_io.h>
#include <sbi/sbi_const.h>
#include <sbi/sbi_hart.h>
#include <sbi/sbi_hartmask.h>
#include <sbi/riscv_atomic.h>
#include <sbi/sbi_platform.h>
#include <sbi_utils/fdt/fdt_helper.h>
#include <sbi_utils/psci/psci_lib.h>
#include <sbi_utils/cci/cci.h>
#include <sbi/sbi_hsm.h>
#include <sbi/sbi_ecall_interface.h>
#include <sbi_utils/psci/psci.h>
#include <sbi/sbi_scratch.h>
#include <sbi/sbi_system.h>
#include <sbi_utils/cache/cacheflush.h>
#include <../../../lib/utils/psci/psci_private.h>
#include <sbi_utils/psci/plat/arm/common/plat_arm.h>
#include <sbi_utils/psci/plat/common/platform.h>
#include <spacemit/spacemit_config.h>
#include <sbi/sbi_domain.h>
#include <sbi/sbi_console.h>

extern struct sbi_platform platform;

#define LOWER_32_BITS		0xffffffffUL

/* reserved for future use */
/* extern unsigned long __plic_regsave_offset_ptr; */

PLAT_CCI_MAP

static void wakeup_other_core(void)
{
	int i;
	u32 hartid, clusterid, cluster_enabled = 0;
	unsigned int cur_hartid = current_hartid();
	u32 cur_clusterid = MPIDR_AFFLVL1_VAL(cur_hartid);
	struct sbi_scratch *scratch = sbi_hartid_to_scratch(cur_hartid);

#if defined(CONFIG_PLATFORM_SPACEMIT_K1X)
	/* set other cpu's boot-entry */
	writel(scratch->warmboot_addr & LOWER_32_BITS, (u32 *)C0_RVBADDR_LO_ADDR);
	writel((scratch->warmboot_addr >> 32) & LOWER_32_BITS, (u32 *)C0_RVBADDR_HI_ADDR);

	writel(scratch->warmboot_addr & LOWER_32_BITS, (u32 *)C1_RVBADDR_LO_ADDR);
	writel((scratch->warmboot_addr >> 32) & LOWER_32_BITS, (u32 *)C1_RVBADDR_HI_ADDR);

#elif defined(CONFIG_PLATFORM_SPACEMIT_K1PRO)
	for (i = 0; i < platform.hart_count; i++) {
		hartid = platform.hart_index2id[i];

	unsigned long core_index = MPIDR_AFFLVL1_VAL(hartid) * PLATFORM_MAX_CPUS_PER_CLUSTER
			+ MPIDR_AFFLVL0_VAL(hartid);

	writel(scratch->warmboot_addr & LOWER_32_BITS, (u32 *)(CORE0_RVBADDR_LO_ADDR + core_index * CORE_RVBADDR_STEP));
	writel((scratch->warmboot_addr >> 32) & LOWER_32_BITS, (u32 *)(CORE0_RVBADDR_HI_ADDR + core_index * CORE_RVBADDR_STEP));
	}
#endif

#ifdef CONFIG_ARM_PSCI_SUPPORT
	unsigned char *cpu_topology = plat_get_power_domain_tree_desc();
#endif

#if defined(CONFIG_PLATFORM_SPACEMIT_K1X)
	/* enable the hw l2 cache flush method for each core */
	/* writel(readl((u32 *)PMU_C0_CAPMP_IDLE_CFG0) | (1 << L2_HARDWARE_CACHE_FLUSH_EN), (u32 *)PMU_C0_CAPMP_IDLE_CFG0); */
	/* writel(readl((u32 *)PMU_C0_CAPMP_IDLE_CFG1) | (1 << L2_HARDWARE_CACHE_FLUSH_EN), (u32 *)PMU_C0_CAPMP_IDLE_CFG1); */
	/* writel(readl((u32 *)PMU_C0_CAPMP_IDLE_CFG2) | (1 << L2_HARDWARE_CACHE_FLUSH_EN), (u32 *)PMU_C0_CAPMP_IDLE_CFG2); */
	/* writel(readl((u32 *)PMU_C0_CAPMP_IDLE_CFG3) | (1 << L2_HARDWARE_CACHE_FLUSH_EN), (u32 *)PMU_C0_CAPMP_IDLE_CFG3); */

	/* writel(readl((u32 *)PMU_C1_CAPMP_IDLE_CFG0) | (1 << L2_HARDWARE_CACHE_FLUSH_EN), (u32 *)PMU_C1_CAPMP_IDLE_CFG0); */
	/* writel(readl((u32 *)PMU_C1_CAPMP_IDLE_CFG1) | (1 << L2_HARDWARE_CACHE_FLUSH_EN), (u32 *)PMU_C1_CAPMP_IDLE_CFG1); */
	/* writel(readl((u32 *)PMU_C1_CAPMP_IDLE_CFG2) | (1 << L2_HARDWARE_CACHE_FLUSH_EN), (u32 *)PMU_C1_CAPMP_IDLE_CFG2); */
	/* writel(readl((u32 *)PMU_C1_CAPMP_IDLE_CFG3) | (1 << L2_HARDWARE_CACHE_FLUSH_EN), (u32 *)PMU_C1_CAPMP_IDLE_CFG3); */
#endif

	// hart0 is already boot up
	for (i = 0; i < platform.hart_count; i++) {
		hartid = platform.hart_index2id[i];

		clusterid = MPIDR_AFFLVL1_VAL(hartid);

		/* we only enable snoop of cluster0 */
		if (0 == (cluster_enabled & BIT(clusterid))) {
			cluster_enabled |= BIT(clusterid);
			if (cur_clusterid == clusterid) {
				cci_enable_snoop_dvm_reqs(clusterid);
			}
#ifdef CONFIG_ARM_PSCI_SUPPORT
			cpu_topology[CLUSTER_INDEX_IN_CPU_TOPOLOGY]++;
#endif
		}

#ifdef CONFIG_ARM_PSCI_SUPPORT
		/* we only support 2 cluster by now */
		if (clusterid == PLATFORM_CLUSTER_COUNT - 1)
			cpu_topology[CLUSTER1_INDEX_IN_CPU_TOPOLOGY]++;
		else
			cpu_topology[CLUSTER0_INDEX_IN_CPU_TOPOLOGY]++;
#endif
	}

/**
 * // reserved for future used
 *   // get the number of plic registers
 *   u32 *regnum_pos;
 *   int noff = -1, fdtlen, regnum, regsize;
 *   const fdt32_t *fdtval;
 *   void *fdt = fdt_get_address();
 *   const struct fdt_match match_table = { .compatible = "riscv,plic0", };
 *
 *   noff = fdt_find_match(fdt, noff, &match_table, NULL);
 *   if (noff >= 0) {
 *	    fdtval = fdt_getprop(fdt, noff, "riscv,ndev", &fdtlen);
 *	    if (fdtlen > 0) {
 *		   regnum = fdt32_to_cpu(*fdtval);
 *		   regsize =
 *			   // regnum + regsize
 *			   sizeof(u32) + sizeof(u32) +
 *			   // plic priority regisrer
 *			   sizeof(u8) * regnum +
 *			   // plic enable register
 *			   (sizeof(u32) * (regnum / 32 + 1) +
 *			   // plic threshold regisrer
 *			   sizeof (u32) * 1) * 2; // smode and machine mode
 *
 *		   __plic_regsave_offset_ptr = sbi_scratch_alloc_offset(regsize);
 *		  if (__plic_regsave_offset_ptr == 0) {
 *			 sbi_hart_hang();
 *		  }
 *	    }
 *   }
 *
 *    if (__plic_regsave_offset_ptr) {
 *	    for (i = 0; i < platform.hart_count; i++) {
 *		    hartid = platform.hart_index2id[i];
 *		    scratch = sbi_hartid_to_scratch(hartid);
 *		    u32 *regnum_pos = sbi_scratch_offset_ptr(scratch, __plic_regsave_offset_ptr);
 *
 *		    regnum_pos[0] = regnum;
 *		    regnum_pos[1] = regsize;
 *		    csi_dcache_clean_invalid_range((uintptr_t)regnum_pos, regsize);
 *	    }
 *    }
 */
}

/*
 * Platform early initialization.
 */
static int spacemit_k1_early_init(bool cold_boot, const struct fdt_match *match)
{
	if (cold_boot) {
		/* initiate cci */
		cci_init(PLATFORM_CCI_ADDR, cci_map, array_size(cci_map));
		/* enable dcache */
		csi_enable_dcache();
		/* wakeup other core ? */
		wakeup_other_core();
		/* initialize */
#ifdef CONFIG_ARM_SCMI_PROTOCOL_SUPPORT
		plat_arm_pwrc_setup();
#endif
#if defined(CONFIG_PLATFORM_SPACEMIT_K1X)
		int rc = sbi_domain_root_add_memrange(REGISTER_PRESERVATION_BASE,
						      REGISTER_PRESERVATION_SIZE, PAGE_SIZE,
						      SBI_DOMAIN_MEMREGION_M_RWX);
		if (rc)
			return rc;

		rc = sbi_domain_root_add_memrange(DDRC_REGISTERS_PRESERVATION_BASE,
						      DDRC_REGISTERS_PRESERVATION_SIZE, DDRC_REGISTERS_PRESERVATION_SIZE,
						      SBI_DOMAIN_MEMREGION_M_RWX);
		if (rc)
			return rc;
#endif
	} else {
#ifdef CONFIG_ARM_PSCI_SUPPORT
		psci_warmboot_entrypoint();
#endif
	}

	return 0;
}

#ifdef CONFIG_ARM_PSCI_SUPPORT
/** Start (or power-up) the given hart */
static int spacemit_hart_start(unsigned int hartid, unsigned long saddr)
{
	return psci_cpu_on_start(hartid, saddr);
}

/**
 * Stop (or power-down) the current hart from running. This call
 * doesn't expect to return if success.
 */
static int spacemit_hart_stop(void)
{
	psci_cpu_off();

	return SBI_ENOTSUPP;
}

static int spacemit_hart_suspend(unsigned int suspend_type)
{
	psci_cpu_suspend(suspend_type, 0, 0);
	return 0;
}

static void spacemit_hart_resume(void)
{
	psci_warmboot_entrypoint();
}

static const struct sbi_hsm_device spacemit_hsm_ops = {
	.name		= "spacemit-hsm",
	.hart_start	= spacemit_hart_start,
	.hart_stop	= spacemit_hart_stop,
	.hart_suspend	= spacemit_hart_suspend,
	.hart_resume	= spacemit_hart_resume,
};

static int spacemit_system_suspend_check(u32 sleep_type)
{
	return sleep_type == SBI_SUSP_SLEEP_TYPE_SUSPEND ? 0 : SBI_EINVAL;
}

static int spacemit_system_suspend(u32 sleep_type, unsigned long mmode_resume_addr)
{
	if (sleep_type != SBI_SUSP_SLEEP_TYPE_SUSPEND)
		return SBI_EINVAL;

	psci_system_suspend(mmode_resume_addr, 0);

	return SBI_OK;
}

static struct sbi_system_suspend_device spacemit_system_suspend_ops = {
	.name = "spacemit-system-suspend",
	.system_suspend_check = spacemit_system_suspend_check,
	.system_suspend = spacemit_system_suspend,
};
#endif

/*
 * Platform final initialization.
 */
static int spacemit_k1_final_init(bool cold_boot, const struct fdt_match *match)
{
#ifdef CONFIG_ARM_PSCI_SUPPORT
	/* for clod boot, we build the cpu topology structure */
	if (cold_boot) {
		sbi_hsm_set_device(&spacemit_hsm_ops);
		/* register system-suspend ops */
		sbi_system_suspend_set_device(&spacemit_system_suspend_ops);
		return psci_setup();
	}
#endif

	return 0;
}

static bool spacemit_cold_boot_allowed(u32 hartid, const struct fdt_match *match)
{
	/* enable core snoop */
	csr_set(CSR_ML2SETUP, 1 << (hartid % PLATFORM_MAX_CPUS_PER_CLUSTER));

	/* dealing with resuming process */
	if ((__sbi_hsm_hart_get_state(hartid) == SBI_HSM_STATE_SUSPENDED)
#ifdef CONFIG_BOOTING_FROM_NO_AI_CORE
			&&
			(hartid == 0 || hartid == PLATFORM_MAX_CPUS_PER_CLUSTER)
#else
			&&
			(hartid == 0)
#endif
			)
		return false;

	return ((hartid == 0
#ifdef CONFIG_BOOTING_FROM_NO_AI_CORE
				|| hartid == PLATFORM_MAX_CPUS_PER_CLUSTER
#endif
				) ? true : false);
}

static const struct fdt_match spacemit_k1_match[] = {
	{ .compatible = "spacemit,k1-pro" },
	{ .compatible = "spacemit,k1x" },
	{ .compatible = "spacemit,k1-x" },
	{ .compatible = "spacemit,k1" },
	{ },
};

#if defined(CONFIG_PLATFORM_SPACEMIT_K1X)

/* SV39 page table constants */
#define SATP64_MODE_SHIFT	60
#define SV39_VPN_BITS		9
#define SV39_VPN_MASK		0x1ffUL
#define SV39_LEVELS		3
#define SV39_VPN_SHIFT(lvl)	(PAGE_SHIFT + SV39_VPN_BITS * (lvl))
#define PTE_SIZE		8
#define PTE_V_BIT		BIT(0)
#define PTE_RWX_MASK		0xeUL
#define PTE_PPN_SHIFT		10

static unsigned long s_addr_to_pa(unsigned long addr)
{
	unsigned long satp = csr_read(CSR_SATP);
	unsigned long mode = (satp & SATP64_MODE) >> SATP64_MODE_SHIFT;

	if (mode == SATP_MODE_OFF)
		return addr;

	if (mode != SATP_MODE_SV39)
		return 0;

	unsigned long ppn = satp & SATP64_PPN;
	unsigned long vpn[SV39_LEVELS] = {
		(addr >> SV39_VPN_SHIFT(2)) & SV39_VPN_MASK,
		(addr >> SV39_VPN_SHIFT(1)) & SV39_VPN_MASK,
		(addr >> SV39_VPN_SHIFT(0)) & SV39_VPN_MASK,
	};

	for (int i = 0; i < SV39_LEVELS; i++) {
		unsigned long *ptep = (unsigned long *)((ppn << PAGE_SHIFT) + vpn[i] * PTE_SIZE);
		unsigned long pte = *ptep;

		if (!(pte & PTE_V_BIT))
			return 0;

		ppn = (pte >> PTE_PPN_SHIFT) & SATP64_PPN;

		if (pte & PTE_RWX_MASK) {
			unsigned long pg_off_bits = PAGE_SHIFT + SV39_VPN_BITS * (2 - i);
			unsigned long offset_mask = BIT(pg_off_bits) - 1;
			return (ppn << PAGE_SHIFT) | (addr & offset_mask);
		}
	}
	return 0;
}

struct addr_range { unsigned long base, size; };

/*
 * True when [pa, pa + len) lies inside [base, base + size).
 *
 * Both bounds are compared by subtraction rather than by testing
 * "pa >= base && pa + len <= base + size": pa is an S-mode supplied address
 * and len a guest-controlled access width, so that form would wrap whenever
 * pa sits near ULONG_MAX. Here the early pa < base check keeps the
 * subtraction below in range, and len <= size - offset - which only runs
 * once pa - base <= size has already been established - cannot wrap either.
 */
static bool range_contains(const struct addr_range *r, unsigned long pa,
			   unsigned long len)
{
	if (pa < r->base)
		return false;

	return pa - r->base <= r->size && len <= r->size - (pa - r->base);
}

static const struct addr_range m_only_ranges[] = {
	{ PMU_C0_CAPMP_IDLE_CFG1,  sizeof(u32) },
	{ PMU_C0_CAPMP_IDLE_CFG0,  3 * sizeof(u32) },	/* PMU_C0_CAPMP_IDLE_CFG0, PMU_CAP_CORE0/1_IDLE_CFG */
	{ PMU_C0_CAPMP_IDLE_CFG2,  2 * sizeof(u32) },
	{ PMU_CAP_CORE2_IDLE_CFG,  2 * sizeof(u32) },
	{ PMU_CAP_CORE4_IDLE_CFG,  8 * sizeof(u32) },	/* PMU_CAP_CORE4-7_IDLE_CFG, PMU_C1_CAPMP_IDLE_CFG0-3 */
	{ C0_RVBADDR_LO_ADDR, 2 * sizeof(u32) },
	{ C1_RVBADDR_LO_ADDR, 2 * sizeof(u32) },
};

static bool pa_is_m_only(unsigned long pa, int len)
{
	for (int i = 0; i < array_size(m_only_ranges); i++) {
		if (range_contains(&m_only_ranges[i], pa, len))
			return true;
	}
	return false;
}

/*
 * Allowlist of DDRC sub-ranges that spacemit_ddrbw.c accesses.
 * Any DDRC address not covered here is denied.
 */
static const struct addr_range ddrc_allowed_ranges[] = {
	/* MC_CONTROL_0: data width and burst length fields */
	{ DDRC_MC_CONTROL_0_PADDR,   sizeof(u32) },
	/* PERF_CNT_CONF0 + PERF_CNT_CONF1 (contiguous, counters 0-6 config) */
	{ DDRC_PERF_CNT_CONF0_PADDR, DDRC_PERF_CNT_CONF_SIZE },
	/* PERF_CNT_CTRL: global start/stop control */
	{ DDRC_PERF_CNT_CTRL_PADDR,  sizeof(u32) },
	/* PERF_CNT_BASE .. +6*4: seven counter value registers */
	{ DDRC_PERF_CNT_DATA_PADDR,  DDRC_PERF_CNT_DATA_SIZE },
	/* AXI bandwidth monitor (DTS base 0xc0058500, size 0x80) */
	{ DDRC_AXI_MON_PADDR,        DDRC_AXI_MON_SIZE },
};

static bool pa_is_ddrc_allowed(unsigned long pa, int len)
{
	for (int i = 0; i < array_size(ddrc_allowed_ranges); i++) {
		if (range_contains(&ddrc_allowed_ranges[i], pa, len))
			return true;
	}
	return false;
}

static bool pa_is_pmu(unsigned long pa, int len)
{
	struct addr_range r = { REGISTER_PRESERVATION_BASE,
				REGISTER_PRESERVATION_SIZE };

	return range_contains(&r, pa, len);
}

static int spacemit_k1_emulate_load(int rlen, unsigned long addr,
				    union sbi_ldst_data *out_val,
				    const struct fdt_match *match)
{
	unsigned long pa = s_addr_to_pa(addr);
	bool in_pmu = pa_is_pmu(pa, rlen);
	bool in_ddrc = pa_is_ddrc_allowed(pa, rlen);

	if (!pa || (!in_pmu && !in_ddrc))
		return SBI_ENODEV;

	if (pa_is_m_only(pa, rlen))
		return SBI_ENODEV;

	/*
	 * Serialize the emulated MMIO access against any prior/next access.
	 * OpenSBI's readl()/writel() only emit "fence i,r" / "fence w,o", which
	 * do NOT order device-read before device-read (or device-write before
	 * device-read). The Spacemit PMU/APMU bus stalls on back-to-back
	 * unsynchronized M-mode reads (as issued by the kernel CCU driver's
	 * recalc_rate loop), so add a full I/O barrier on both sides of each
	 * emulated access.
	 */
	mb();
	switch (rlen) {
	case 1: out_val->data_bytes[0] = readb((volatile void *)pa); break;
	case 2: out_val->data_u32 = readw((volatile void *)pa); break;
	case 4: out_val->data_u32 = readl((volatile void *)pa); break;
	case 8: out_val->data_u64 = readq((volatile void *)pa); break;
	default: return SBI_EINVAL;
	}
	mb();
	return 0;
}

static int spacemit_k1_emulate_store(int wlen, unsigned long addr,
				     union sbi_ldst_data in_val,
				     const struct fdt_match *match)
{
	unsigned long pa = s_addr_to_pa(addr);
	bool in_pmu = pa_is_pmu(pa, wlen);
	bool in_ddrc = pa_is_ddrc_allowed(pa, wlen);

	if (!pa || (!in_pmu && !in_ddrc))
		return SBI_ENODEV;

	if (pa_is_m_only(pa, wlen))
		return SBI_ENODEV;

	/*
	 * Serialize the emulated MMIO access against any prior/next access.
	 * OpenSBI's readl()/writel() only emit "fence i,r" / "fence w,o", which
	 * do NOT order device-read before device-read (or device-write before
	 * device-read). The Spacemit PMU/APMU bus stalls on back-to-back
	 * unsynchronized M-mode reads (as issued by the kernel CCU driver's
	 * recalc_rate loop), so add a full I/O barrier on both sides of each
	 * emulated access.
	 */
	mb();
	switch (wlen) {
	case 1: writeb(in_val.data_bytes[0], (volatile void *)pa); break;
	case 2: writew(in_val.data_u32, (volatile void *)pa); break;
	case 4: writel(in_val.data_u32, (volatile void *)pa); break;
	case 8: writeq(in_val.data_u64, (volatile void *)pa); break;
	default: return SBI_EINVAL;
	}
	mb();
	return 0;
}
#endif /* CONFIG_PLATFORM_SPACEMIT_K1X */

const struct platform_override spacemit_k1 = {
	.match_table = spacemit_k1_match,
	.early_init = spacemit_k1_early_init,
	.final_init = spacemit_k1_final_init,
	.cold_boot_allowed = spacemit_cold_boot_allowed,
#if defined(CONFIG_PLATFORM_SPACEMIT_K1X)
	.emulate_load = spacemit_k1_emulate_load,
	.emulate_store = spacemit_k1_emulate_store,
#endif
};
