/*
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <libfdt.h>
#include <platform_override.h>
#include <sbi/riscv_asm.h>
#include <sbi/riscv_encoding.h>
#include <sbi/riscv_io.h>
#include <sbi/sbi_console.h>
#include <sbi/sbi_const.h>
#include <sbi/sbi_hart.h>
#include <sbi/sbi_hartmask.h>
#include <sbi/riscv_atomic.h>
#include <sbi/sbi_platform.h>
#include <sbi/sbi_hsm.h>
#include <sbi/sbi_ipi.h>
#include <sbi/sbi_ecall_interface.h>
#include <sbi/sbi_scratch.h>
#include <sbi/sbi_string.h>
#include <sbi/sbi_domain.h>
#include <sbi/sbi_timer.h>
#include <sbi/sbi_trap_ldst.h>
#include <sbi_utils/fdt/fdt_helper.h>
#include <sbi_utils/gpio/fdt_gpio_spacemit.h>
#include <sbi_utils/gpio/gpio_spacemit.h>
#include <sbi_utils/irqchip/imsic.h>
#include <spacemit/spacemit_config.h>
#include <sbi_utils/cache/cache.h>
#include <sbi_utils/cci/cci.h>

/* Sv39 page-table walk constants */
#define SATP64_MODE_SHIFT	60
#define SV39_LEVELS		3
#define SV39_VPN_BITS		9
#define SV39_VPN_MASK		((1UL << SV39_VPN_BITS) - 1)
#define SV39_VPN2_SHIFT		30
#define SV39_VPN1_SHIFT		21
#define SV39_VPN0_SHIFT		PAGE_SHIFT
#define PTE_V			(1UL << 0)	/* valid */
#define PTE_RWX			(0xeUL)		/* leaf: R|W|X any set */
#define PTE_PPN_SHIFT		10

static const struct fdt_match spacemit_k3_mach[] = {
	{ .compatible = "spacemit,k3" },
	{ .compatible = "riscv-spacemit" },
	{ },
};

PLAT_CCI_MAP;
extern struct sbi_platform platform;
extern void _start_warm(unsigned long);
extern void _start_warm_dummy(unsigned long);

void boot_entry_dummy(unsigned long sc)
{
	unsigned int hartid = current_hartid();
	/* Only hart8 (C2) and hart12 (C3) enter the dummy path. */
	unsigned long boot_addr = hartid == 8 ? C2_RVBADDR_LO_ADDR :
					      C3_RVBADDR_LO_ADDR;

	/* set the vector load instructions to bypass L1 cache,only cached in the L2 cache */
	csr_set(CSR_PERF_CTRL, VEC_L1BYPASS);
	/* Increase the L2 prefetch distance to 56 entries */
	csr_set(CSR_PREFETCH_CTRL, L2_PERF_DIST);
	/* Turn off full address correlation check to improve L2 performance */
	csr_clear(CSR_ML2HINT, CIU_DEPD_DIS);
	csr_set(CSR_ML2HINT, CIU_MER_DIS);

	/* devote early */
	spacemit_devote_pwrdown_cluster(current_hartid());

	/* de-vote core acpr */
	spacemit_devote_core_apcr(current_hartid());

	/* Restore the normal warm-boot entry for this cluster. */
	writel((unsigned long)_start_warm & 0xffffffff, (void *)boot_addr);
	writel((unsigned long)_start_warm >> 32, (void *)(boot_addr + 4));

	spacemit_vote_powrdown_core(hartid);

	/* disable local timer */
	csr_write(CSR_STIMECMP, 0xffffffffffffffff);
	/* disable all irq */
	csr_clear(CSR_MIE, MIP_SSIP | MIP_MSIP | MIP_STIP | MIP_MTIP | MIP_SEIP | MIP_MEIP);
	/* disable prefetch */
	csi_disable_data_preftch();
	asm volatile ("fence iorw, iorw");
	/* flush dcache all */
	csi_flush_dcache_all();
	asm volatile ("fence iorw, iorw");
	/* disable i/d cache */
	csi_disable_cache();
	asm volatile ("fence iorw, iorw");
	/* disable core snoop */
	csr_clear(CSR_ML2SETUP, 1 << (current_hartid() % PLATFORM_MAX_CPUS_PER_CLUSTER));
	asm volatile ("fence iorw, iorw");

	while (1)
		wfi();
}

#define CPU_TO_CLUSTER(cpu)    ((cpu) / PLATFORM_MAX_CPUS_PER_CLUSTER)

/*
 * Fixup the linux-mem memregion node to match actual DDR configuration
 * detected by SPL. Updates both the base and order properties so the
 * linux_mem region accurately covers the physical DDR range.
 */
static int spacemit_k3_fixup_linux_mem(const void *fdt)
{
	int mem_off, domains_off, linux_mem_off, len;
	const u32 *reg_prop;
	u64 ddr_base, ddr_size;
	u32 new_order, min_order_for_base, min_order_for_size;
	u32 order_val;
	int err;

	/* Find /memory node to read actual DDR configuration */
	mem_off = fdt_path_offset(fdt, "/memory");
	if (mem_off < 0) {
		mem_off = fdt_path_offset(fdt, "/memory@100000000");
		if (mem_off < 0) {
			sbi_printf("spacemit_k3_fixup: /memory node not found\n");
			return mem_off;
		}
	}

	/* Read DDR base and size from memory node's reg property */
	reg_prop = fdt_getprop(fdt, mem_off, "reg", &len);
	if (!reg_prop || len < 16) {
		sbi_printf("spacemit_k3_fixup: invalid memory reg property\n");
		return SBI_EINVAL;
	}

	ddr_base = ((u64)fdt32_to_cpu(reg_prop[0]) << 32) | fdt32_to_cpu(reg_prop[1]);
	ddr_size = ((u64)fdt32_to_cpu(reg_prop[2]) << 32) | fdt32_to_cpu(reg_prop[3]);

	sbi_printf("spacemit_k3_fixup: DDR [0x%lx - 0x%lx], size=0x%lx (%lu GB)\n",
		   ddr_base, ddr_base + ddr_size - 1, ddr_size, ddr_size >> 30);

	/* Calculate minimum order for base alignment
	 * base must be 2^order aligned, so find the highest set bit in base
	 * For 0x100000000 (4GB), this is bit 32, so min order = 32 */
	min_order_for_base = 0;
	if (ddr_base != 0) {
		u64 base_alignment = ddr_base & -ddr_base;  /* Isolate lowest set bit */
		while ((1ULL << min_order_for_base) < base_alignment)
			min_order_for_base++;
	}

	/* Calculate minimum order to cover DDR size
	 * Need 2^order >= ddr_size, so order = ceil(log2(ddr_size)) */
	min_order_for_size = 0;
	if (ddr_size > 1) {
		u64 size_minus_1 = ddr_size - 1;
		while ((1ULL << min_order_for_size) <= size_minus_1)
			min_order_for_size++;
	}

	/* Final order must satisfy both constraints */
	new_order = (min_order_for_base > min_order_for_size) ?
		    min_order_for_base : min_order_for_size;

	sbi_printf("spacemit_k3_fixup: calculated order: base_align=%u, size_cover=%u, final=%u (2^%u = %llu GB)\n",
		   min_order_for_base, min_order_for_size, new_order,
		   new_order, (1ULL << new_order) >> 30);

	/* Find /chosen/opensbi-domains/linux-mem node */
	domains_off = fdt_path_offset(fdt, "/chosen/opensbi-domains");
	if (domains_off < 0) {
		sbi_printf("spacemit_k3_fixup: opensbi-domains not found\n");
		return domains_off;
	}

	/* Find linux-mem memregion node */
	linux_mem_off = -1;
	int subnode;
	const char *name;
	fdt_for_each_subnode(subnode, fdt, domains_off) {
		name = fdt_get_name(fdt, subnode, NULL);
		if (name && !sbi_strncmp(name, "linux-mem", 9) && name[9] == '\0') {
			linux_mem_off = subnode;
			break;
		}
	}

	if (linux_mem_off < 0) {
		sbi_printf("spacemit_k3_fixup: linux-mem node not found\n");
		return SBI_ENOENT;
	}

	/* Update the base property in linux-mem node (64-bit address as two u32) */
	u32 base_cells[2];
	base_cells[0] = cpu_to_fdt32((u32)(ddr_base >> 32));  /* high 32 bits */
	base_cells[1] = cpu_to_fdt32((u32)(ddr_base & 0xFFFFFFFF));  /* low 32 bits */
	err = fdt_setprop((void *)fdt, linux_mem_off, "base", base_cells, sizeof(base_cells));
	if (err < 0) {
		sbi_printf("spacemit_k3_fixup: failed to update base property (%d)\n", err);
		return err;
	}

	/* Update the order property in linux-mem node */
	order_val = cpu_to_fdt32(new_order);
	err = fdt_setprop((void *)fdt, linux_mem_off, "order", &order_val, sizeof(order_val));
	if (err < 0) {
		sbi_printf("spacemit_k3_fixup: failed to update order property (%d)\n", err);
		return err;
	}

	sbi_printf("spacemit_k3_fixup: updated linux-mem base=0x%lx, order=0x%x (2^%u = %llu GB)\n",
		   ddr_base, new_order, new_order, (1ULL << new_order) >> 30);

	return 0;
}

static int spacemit_k3_early_init(bool cold_boot, const void *fdt, const struct fdt_match *match)
{
	int i, rc;
	unsigned int hartid;
	unsigned long cluster_id;
	struct sbi_scratch *scratch;

	if (cold_boot) {
		/* Fixup linux_mem memregion order based on actual DDR size */
		rc = spacemit_k3_fixup_linux_mem(fdt);
		if (rc) {
			sbi_printf("spacemit_k3: failed to fixup linux_mem (%d)\n", rc);
			/* Non-fatal, continue with original DTS values */
		}

		/* Initialize the CCI */
		cci_init(PLATFORM_CCI_ADDR, cci_map, array_size(cci_map));

		/* set the bootv of each cluster */
		for (i = 0; i < platform.hart_count; i += PLATFORM_MAX_CPUS_PER_CLUSTER) {

			hartid = platform.hart_index2id[i];
			scratch = sbi_hartid_to_scratch(hartid);

			cluster_id = CPU_TO_CLUSTER(hartid);

                        switch (cluster_id) {
                        case 0:
				writel(scratch->warmboot_addr & 0xffffffff, (unsigned int *)(C0_RVBADDR_LO_ADDR));
				writel((scratch->warmboot_addr >> 32) & 0xffffffff, (unsigned int*)(C0_RVBADDR_HI_ADDR));

				/* using hw type to flush l2 cache */
				writel(PMU_L2_FLUSH_HW_EN | PMU_L2_FLUSH_HW_TYPE, (unsigned int *)PMU_C0_L2_FLUSH_CTRL);
				break;
                       case 1:
				writel(scratch->warmboot_addr & 0xffffffff, (unsigned int *)(C1_RVBADDR_LO_ADDR));
				writel((scratch->warmboot_addr >> 32) & 0xffffffff, (unsigned int*)(C1_RVBADDR_HI_ADDR));

				/* using hw type to flush l2 cache */
				writel(PMU_L2_FLUSH_HW_EN | PMU_L2_FLUSH_HW_TYPE, (unsigned int *)PMU_C1_L2_FLUSH_CTRL);
				break;
                       case 2:
				writel(scratch->warmboot_addr & 0xffffffff, (unsigned int *)(C2_RVBADDR_LO_ADDR));
				writel((scratch->warmboot_addr >> 32) & 0xffffffff, (unsigned int*)(C2_RVBADDR_HI_ADDR));

				/* using hw type to flush l2 cache */
				writel(PMU_L2_FLUSH_HW_EN | PMU_L2_FLUSH_HW_TYPE, (unsigned int *)PMU_C2_L2_FLUSH_CTRL);
				break;
                       case 3:
				writel(scratch->warmboot_addr & 0xffffffff, (unsigned int *)(C3_RVBADDR_LO_ADDR));
				writel((scratch->warmboot_addr >> 32) & 0xffffffff, (unsigned int*)(C3_RVBADDR_HI_ADDR));

				/* using hw type to flush l2 cache */
				writel(PMU_L2_FLUSH_HW_EN | PMU_L2_FLUSH_HW_TYPE, (unsigned int *)PMU_C3_L2_FLUSH_CTRL);
				break;
			default:
				break;
			}

		}

		/* Enable CCI snoop and DVM requests for all interfaces */
		cci_enable_snoop_dvm_reqs(0);
		cci_enable_snoop_dvm_reqs(1);
		cci_enable_snoop_dvm_reqs(2);
		cci_enable_snoop_dvm_reqs(3);
		cci_enable_snoop_dvm_reqs(4);
		cci_enable_snoop_dvm_reqs(5);
		cci_enable_snoop_dvm_reqs(6);

		for (i = 0; i < platform.hart_count; ++i)
			/* devote the cluster */
			spacemit_devote_pwrdown_cluster(i);

		/* Pre-warm C2/C3 so their CPU clock switches can complete. */
		writel(((unsigned long)_start_warm_dummy) & 0xffffffff, (unsigned int *)(C2_RVBADDR_LO_ADDR));
		writel((((unsigned long)_start_warm_dummy) >> 32) & 0xffffffff, (unsigned int*)(C2_RVBADDR_HI_ADDR));
		writel((1 << 8), (unsigned int *)PMU_CAP_CORE8_WAKEUP);

		writel((unsigned long)_start_warm_dummy & 0xffffffff,
		       (void *)C3_RVBADDR_LO_ADDR);
		writel((unsigned long)_start_warm_dummy >> 32,
		       (void *)C3_RVBADDR_HI_ADDR);
		writel(1 << 12, (void *)PMU_CAP_CORE12_WAKEUP);

		/* deassert dmasys reset for cpus reach all tcm range */
		writel(1, (unsigned int *)DMASYS_RESET);
		/* enable dmasys clk for cpus reach all tcm range */
		writel(1, (unsigned int *)DMASYS_CLK_EN);

		/*
		 * Protect reserved memory regions: no R/W/X for M/S/U modes.
		 * ENF_PERMISSIONS locks the PMP entry so M-mode is also denied.
		 * Protect the rcpu runtime environment from corruption
		 */
		rc = sbi_domain_root_add_memrange(RCPU0_RUNTIME_SPACE_BASE_ADDR, RCPU0_RUNTIME_SPACE_SIZE, RCPU0_MEMRANGE_GRAN,
						  SBI_DOMAIN_MEMREGION_ENF_PERMISSIONS);
		if (rc)
			return rc;

		rc = sbi_domain_root_add_memrange(RCPU1_RUNTIME_SPACE_BASE_ADDR, RCPU1_RUNTIME_SPACE_SIZE, RCPU1_MEMRANGE_GRAN,
						  SBI_DOMAIN_MEMREGION_ENF_PERMISSIONS);
		if (rc)
			return rc;

		rc = sbi_domain_root_add_memrange(RCPU_DTB_SPACE_BASE_ADDR, RCPU_DTB_SPACEMI_SIZE, RCPU_DTB_MEMRANGE_GRAN,
						  SBI_DOMAIN_MEMREGION_ENF_PERMISSIONS);
		if (rc)
			return rc;

		rc = sbi_domain_root_add_memrange(REGISTER_PRESERVATION_BASE, REGISTER_PRESERVATION_SIZE, PAGE_SIZE,
						  SBI_DOMAIN_MEMREGION_M_RWX);
		if (rc)
			return rc;
	} else {
		unsigned int current_hartid = current_hartid();

		cluster_id = CPU_TO_CLUSTER(current_hartid);
	}

	return 0;
}


unsigned long hart_imisc_save_offset;

/* Forward declaration */
static int spacemit_k3_fdt_fixup(void *fdt, const struct fdt_match *match);

/*
 * fdt_cpu_fixup() runs on the cold-boot hart (hart 0, RTT domain) and
 * disables cpu nodes for every hart not in the cold-boot domain — including
 * all of the Linux domain's harts.  Since the FDT is shared across
 * all domains in AMP configuration, ALL assigned harts must be enabled.
 *
 * This callback runs after fdt_cpu_fixup() and re-enables cpu nodes for
 * EVERY hart that is assigned to ANY domain, so each domain sees all its
 * own harts as enabled when it boots.
 */
static int spacemit_k3_post_fdt_fixup(void *fdt, const struct fdt_match *match)
{
	struct sbi_domain *dom;
	int cpus_offset, cpu_offset, err;
	u32 hartid, hartindex;

	cpus_offset = fdt_path_offset(fdt, "/cpus");
	if (cpus_offset < 0)
		return 0;

	fdt_for_each_subnode(cpu_offset, fdt, cpus_offset) {
		err = fdt_parse_hart_id(fdt, cpu_offset, &hartid);
		if (err)
			continue;

		hartindex = sbi_hartid_to_hartindex(hartid);
		if (hartindex == (u32)-1)
			continue;

		/*
		 * Enable this cpu node if it is assigned to ANY domain.
		 * Since the FDT is shared across domains, each domain's kernel
		 * will parse it and only use the harts that are actually started.
		 */
		sbi_domain_for_each(dom) {
			if (sbi_domain_is_assigned_hart(dom, hartindex)) {
				fdt_setprop_string(fdt, cpu_offset,
						   "status", "okay");
				break;
			}
		}
	}

#if defined(CONFIG_PLATFORM_GPIO_DISPATCHER)
	/*
	 * Runs on every HART after the irqchip init. Parsing is idempotent,
	 * and registering the dispatcher on each HART enables the EIID
	 * locally so any HART can take the interrupt.
	 */
	fdt_gpio_spacemit_parse(fdt);
	return imsic_register_ext_irq(GPIO_SPACEMIT_DISPATCH_EIID,
				      gpio_spacemit_handle_irq);
#else
	return 0;
#endif
}

static int spacemit_k3_final_init(bool cold_boot, void *fdt, const struct fdt_match *match)
{
	if (cold_boot) {
		hart_imisc_save_offset = sbi_scratch_alloc_offset(sizeof(struct imsic_config));

		spacemit_k3_fdt_fixup(fdt, match);
	}

	return 0;
}

/*
 * For AMP configurations, split physical DDR between Linux and RT-Thread:
 *   - RT-Thread gets a reserved region at the TOP of the 4GB window
 *     (base 0x1_c000_0000). Its size is calculated from the rtthread-mem
 *     memregion's base and order properties (size = 2^order).
 *   - Linux gets the remaining LOW memory starting at the real DDR base
 *     (0x1_0000_0000), with its size covering the full DDR minus RT-Thread's
 *     reserved slice.
 *
 * The memory node base/size was already fixed up by SPL to reflect actual
 * DDR. This function carves out RT-Thread's slice from the top, updates the
 * FDT memory node to reflect Linux's reduced view, and (on the cold-boot
 * hart, which is the rtthread-domain boot hart) redirects scratch->next_addr
 * to RT-Thread's entry point at the top of its reserved region.
 */
static int spacemit_k3_fdt_fixup(void *fdt, const struct fdt_match *match)
{
	struct sbi_domain *tmp_dom;
	int noff, len, dom_off = -1, subnode, domain_count = 0;
	int resv_off = -1, rt_node = -1;
	const char *name;
	const u32 *reg_prop, *size_prop;
	u64 rt_size = 0, rt_addr;
	u32 rt_reg[4];
	char node_name[64];
	int err;

	/* Only act in AMP configuration (more than one domain) */
	sbi_domain_for_each(tmp_dom)
		domain_count++;
	if (domain_count <= 1)
		return 0;

	/* Find rtthread-mem memregion node and read its base/order */
	noff = fdt_path_offset(fdt, "/chosen/opensbi-domains");
	if (noff < 0) {
		sbi_printf("spacemit_k3_fdt_fixup: opensbi-domains node not found\n");
		return 0;
	}

	fdt_for_each_subnode(subnode, fdt, noff) {
		name = fdt_get_name(fdt, subnode, NULL);
		if (name && !sbi_strncmp(name, "rtthread-mem", 12) &&
		    name[12] == '\0') {
			dom_off = subnode;
			break;
		}
	}
	if (dom_off < 0) {
		sbi_printf("spacemit_k3_fdt_fixup: rtthread-mem node not found\n");
		return 0;
	}

	/* Read base property (64-bit address as two u32) */
	reg_prop = fdt_getprop(fdt, dom_off, "base", &len);
	if (!reg_prop || len < 8) {
		sbi_printf("spacemit_k3_fdt_fixup: rtthread-mem base missing\n");
		return 0;
	}
	rt_addr = ((u64)fdt32_to_cpu(reg_prop[0]) << 32) | fdt32_to_cpu(reg_prop[1]);

	/* Read order property to calculate size: size = 2^order */
	size_prop = fdt_getprop(fdt, dom_off, "order", &len);
	if (!size_prop || len < 4) {
		sbi_printf("spacemit_k3_fdt_fixup: rtthread-mem order missing\n");
		return 0;
	}
	u32 order = fdt32_to_cpu(size_prop[0]);
	if (order > 63) {
		sbi_printf("spacemit_k3_fdt_fixup: invalid order %u\n", order);
		return SBI_EINVAL;
	}
	rt_size = 1ULL << order;

	/* Find or create /reserved-memory node */
	resv_off = fdt_path_offset(fdt, "/reserved-memory");
	if (resv_off < 0) {
		resv_off = fdt_add_subnode(fdt, 0, "reserved-memory");
		if (resv_off < 0) {
			sbi_printf("spacemit_k3_fdt_fixup: failed to create reserved-memory (%d)\n",
				   resv_off);
			return resv_off;
		}
		/* Set #address-cells and #size-cells */
		err = fdt_setprop_u32(fdt, resv_off, "#address-cells", 2);
		if (err < 0)
			return err;
		err = fdt_setprop_u32(fdt, resv_off, "#size-cells", 2);
		if (err < 0)
			return err;
		err = fdt_setprop_empty(fdt, resv_off, "ranges");
		if (err < 0)
			return err;
	}

	/* Create rtthread-mem@<addr> node name */
	sbi_snprintf(node_name, sizeof(node_name), "rtthread-mem@%lx", rt_addr);

	/* Add rtthread-mem reserved-memory region */
	rt_node = fdt_add_subnode(fdt, resv_off, node_name);
	if (rt_node < 0) {
		sbi_printf("spacemit_k3_fdt_fixup: failed to add rtthread-mem node (%d)\n",
			   rt_node);
		return rt_node;
	}

	/* Set reg property for RT-Thread memory region */
	rt_reg[0] = cpu_to_fdt32((u32)(rt_addr >> 32));
	rt_reg[1] = cpu_to_fdt32((u32)rt_addr);
	rt_reg[2] = cpu_to_fdt32((u32)(rt_size >> 32));
	rt_reg[3] = cpu_to_fdt32((u32)rt_size);
	err = fdt_setprop(fdt, rt_node, "reg", rt_reg, sizeof(rt_reg));
	if (err < 0) {
		sbi_printf("spacemit_k3_fdt_fixup: failed to set reg property (%d)\n",
			   err);
		return err;
	}

	/* Set no-map property to prevent Linux from mapping this region */
	err = fdt_setprop_empty(fdt, rt_node, "no-map");
	if (err < 0) {
		sbi_printf("spacemit_k3_fdt_fixup: failed to set no-map property (%d)\n",
			   err);
		return err;
	}

	sbi_printf("spacemit_k3_fdt_fixup: reserved RT-Thread memory [0x%lx-0x%lx] size=0x%lx\n",
		   rt_addr, rt_addr + rt_size - 1, rt_size);

	/* Note: Do NOT override scratch->next_addr here!
	 * sbi_domain_finalize() has already set it to dom->next_addr from DTS,
	 * which is the correct RT-Thread entry point (0x2_80000000).
	 * The rt_addr calculated above is just the physical memory base,
	 * not necessarily the code entry point.
	 */

	return 0;
}


static bool spacemit_k3_cold_boot_allowed(u32 hartid, const struct fdt_match *match)
{
	/* enable core snoop ,iprf and tprf*/
	csr_set(CSR_ML2SETUP, 1 << (hartid % PLATFORM_MAX_CPUS_PER_CLUSTER) | IPRF | TPRF);

	if (hartid >= 8) {
		/* Set the vector load instructions to bypass L1 cache,only cached in the L2 cache */
		csr_set(CSR_PERF_CTRL, VEC_L1BYPASS);
		/* Increase the L2 prefetch distance to 56 entries */
		csr_set(CSR_PREFETCH_CTRL, L2_PERF_DIST);
		/* Turn off full address correlation check to improve L2 performance */
		csr_clear(CSR_ML2HINT, CIU_DEPD_DIS);
		/* Disbale read and prefetch transaction merge */
		csr_set(CSR_ML2HINT, CIU_MER_DIS);
	} else {
		/* Disable ifu fusion type5 */
		csr_set(CSR_MVMD1, IFU_FUSION_TYPE5_DIS);
	}

	/* enable the rvtrace clk by default */
	csr_set(CSR_ML2HINT, TRACE_TOP_ICGEN);

	/* devote early */
	spacemit_devote_pwrdown_cluster(hartid);

	/* de-vote core acpr */
	spacemit_devote_core_apcr(hartid);

	/* dealing with resuming process */
	if ((__sbi_hsm_hart_get_state(hartid) == SBI_HSM_STATE_SUSPENDED) && (hartid == 0))
		return false;

	return ((hartid == 0) ? true : false);
}

/*
 * Translate the address from stval to a physical address.
 * If S-mode MMU is off (satp.MODE == Bare), stval already is a physical address.
 * Otherwise walk the Sv39/Sv48 page tables, which M-mode can read directly.
 * Returns 0 on translation failure.
 */
static unsigned long s_addr_to_pa(unsigned long addr)
{
	unsigned long satp = csr_read(CSR_SATP);
	unsigned long mode = (satp & SATP64_MODE) >> SATP64_MODE_SHIFT;

	/* Bare mode: no translation, addr is already physical */
	if (mode == SATP_MODE_OFF)
		return addr;

	if (mode != SATP_MODE_SV39)
		return 0;

	unsigned long ppn = satp & SATP64_PPN;
	unsigned long vpn[SV39_LEVELS] = {
		(addr >> SV39_VPN2_SHIFT) & SV39_VPN_MASK,
		(addr >> SV39_VPN1_SHIFT) & SV39_VPN_MASK,
		(addr >> SV39_VPN0_SHIFT) & SV39_VPN_MASK,
	};

	for (int i = 0; i < SV39_LEVELS; i++) {
		unsigned long *ptep = (unsigned long *)((ppn << PAGE_SHIFT) + vpn[i] * sizeof(unsigned long));
		unsigned long pte = *ptep;

		if (!(pte & PTE_V))
			return 0; /* invalid PTE */

		ppn = (pte >> PTE_PPN_SHIFT) & SATP64_PPN;

		if (pte & PTE_RWX) { /* leaf PTE: R|W|X set */
			unsigned long pg_off_bits = PAGE_SHIFT + SV39_VPN_BITS * (2 - i);
			unsigned long offset_mask = (1UL << pg_off_bits) - 1;
			return (ppn << PAGE_SHIFT) | (addr & offset_mask);
		}
	}
	return 0;
}

/*
 * Registers within REGISTER_PRESERVATION that are strictly M-mode only.
 * S-mode accesses to these must NOT be emulated — return SBI_ENODEV so the
 * fault is redirected back to S-mode as a real access error.
 *
 * Covers: C0-C3 RVBADDR LO/HI, PMU_CAP_CORE*_WAKEUP,
 *         PMU_CAP_CORE*_IDLE_CFG, PMU_CX_CAPMP_IDLE_CFG*.
 */
struct addr_range {
	unsigned long base;
	unsigned long size;
};

static const struct addr_range m_only_ranges[] = {
	{ C0_RVBADDR_LO_ADDR, 2 * sizeof(u32) },
	{ C1_RVBADDR_LO_ADDR, 2 * sizeof(u32) },
	{ C2_RVBADDR_LO_ADDR, 2 * sizeof(u32) },
	{ C3_RVBADDR_LO_ADDR, 2 * sizeof(u32) },
	{ PMU_CX_CAPMP_IDLE_CFG1,  sizeof(u32) },		/* CFG1 */
	{ PMU_CX_CAPMP_IDLE_CFG0, 7 * sizeof(u32) },		/* CFG0, IDLE_CFG0/1, WAKEUP0-3 */
	{ PMU_CX_CAPMP_IDLE_CFG2, 2 * sizeof(u32) },		/* CFG2/3 */
	{ PMU_CAP_CORE2_IDLE_CFG, 2 * sizeof(u32) },		/* IDLE_CFG2/3 */
	{ PMU_CAP_CORE12_IDLE_CFG, 12 * sizeof(u32) },		/* IDLE_CFG12-15, CX_CFG12-15, WAKEUP12-15 */
	{ PMU_CAP_CORE4_IDLE_CFG,  12 * sizeof(u32) },		/* IDLE_CFG4-7, CX_CFG4-7, WAKEUP4-7 */
	{ PMU_CAP_CORE8_IDLE_CFG,  12 * sizeof(u32) },		/* IDLE_CFG8-11, CX_CFG8-11, WAKEUP8-11 */
};

static bool pa_is_m_only(unsigned long pa, int len)
{
	for (int i = 0; i < array_size(m_only_ranges); i++) {
		if (pa >= m_only_ranges[i].base &&
		    pa + len <= m_only_ranges[i].base + m_only_ranges[i].size)
			return true;
	}
	return false;
}

static int spacemit_k3_emulate_load(int rlen, unsigned long addr,
				    union sbi_ldst_data *out_val,
				    const struct fdt_match *match)
{
	unsigned long pa = s_addr_to_pa(addr);

	if (!pa || pa < REGISTER_PRESERVATION_BASE ||
	    pa + rlen > REGISTER_PRESERVATION_BASE + REGISTER_PRESERVATION_SIZE)
		return SBI_ENODEV;

	/* M-mode-only registers: refuse S-mode emulation */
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

static int spacemit_k3_emulate_store(int wlen, unsigned long addr,
				     union sbi_ldst_data in_val,
				     const struct fdt_match *match)
{
	unsigned long pa = s_addr_to_pa(addr);

	if (!pa || pa < REGISTER_PRESERVATION_BASE ||
	    pa + wlen > REGISTER_PRESERVATION_BASE + REGISTER_PRESERVATION_SIZE)
		return SBI_ENODEV;

	/* M-mode-only registers: refuse S-mode emulation */
	if (pa_is_m_only(pa, wlen))
		return SBI_ENODEV;

	/* See comment in spacemit_k3_emulate_load(): full I/O barrier. */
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

static int spacemit_k3_vendor_ext_provider(long funcid,
				    struct sbi_trap_regs *regs,
				    struct sbi_ecall_return *out,
				    const struct fdt_match *match)
{
	(void)regs;
	(void)match;
	(void)out;

	switch (funcid) {
#if defined(CONFIG_PLATFORM_GPIO_DISPATCHER)
	case GPIO_SBI_REGISTER_ROUTE:
		if ((regs->a0 & ~0xffffffffUL) ||
		    (regs->a1 & ~0xffffUL) ||
		    (regs->a2 & ~0xffffUL) ||
		    (regs->a3 & ~0xffffffffUL) ||
		    regs->a3 < GPIO_IRQ_RISING ||
		    regs->a3 > GPIO_IRQ_BOTH)
			return SBI_EINVAL;
		return gpio_spacemit_register_route((u32)regs->a0,
						    (u16)regs->a1,
						    (u16)regs->a2,
						    (u32)regs->a3);
	case GPIO_SBI_UNREGISTER_ROUTE:
		if (regs->a0 & ~0xffffffffUL)
			return SBI_EINVAL;
		return gpio_spacemit_unregister_route((u32)regs->a0);
	case GPIO_SBI_UPDATE_ROUTE:
		if ((regs->a0 & ~0xffffffffUL) ||
		    (regs->a1 & ~0xffffUL) ||
		    (regs->a2 & ~0xffffUL))
			return SBI_EINVAL;
		return gpio_spacemit_update_route((u32)regs->a0,
						  (u16)regs->a1,
						  (u16)regs->a2);
#endif
	default:
		return SBI_ENOTSUPP;
	}
}

const struct platform_override spacemit_k3 = {
	.match_table = spacemit_k3_mach,
	.early_init = spacemit_k3_early_init,
	.final_init = spacemit_k3_final_init,
	.fdt_fixup = spacemit_k3_post_fdt_fixup,
	.cold_boot_allowed = spacemit_k3_cold_boot_allowed,
	.emulate_load = spacemit_k3_emulate_load,
	.emulate_store = spacemit_k3_emulate_store,
	.vendor_ext_provider = spacemit_k3_vendor_ext_provider,
};
