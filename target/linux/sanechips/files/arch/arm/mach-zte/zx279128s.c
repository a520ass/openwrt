// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Navid Ghahremani <ghahramani.navid@gmail.com>
 */

#include <asm/barrier.h>
#include <asm/mach/arch.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/printk.h>

/*
 * The block at 0x00a20000 routes the DMA of the PCIe controllers through
 * the Cortex-A9 Accelerator Coherency Port, so that those masters snoop
 * the CPU caches.  Out of reset the window is off and PCIe DMA is not
 * coherent: every mt76 buffer map/unmap is then a cache maintenance
 * operation under the global L2C lock (CONFIG_CACHE_L2X0_IO_LOCK), a path
 * the stock firmware never runs because it programs this block first.
 *
 * The values below were read back from the stock GM630 vmlinux
 * (zx279128_init_machine @ c0715268; its static map puts VA 0xf0200000 on
 * PA 0x00a20000, see zx_io_desc), and they are identical to the ones the
 * E2631 port (MT7916 on the same SoC) verified on hardware:
 *
 *   [0x80] = 0x40000001   window start (DRAM at 0x40000000) | enable
 *   [0x84] = 0xbfffffff   window end
 *   [0x88] = 0x1f0f1f0f   AxCACHE/AxUSER of the two master ports
 *   [0x78] = 0x1f0f1f0f
 *   [0x00] = 0x0d000000   port enables (bits 26, 27; reset value 0x01000000)
 *
 * A board opts in by carrying a "zte,zx279128s-acp" node and by marking
 * the PCIe controllers behind it dma-coherent.  The two must go together:
 * dma-coherent without the window corrupts memory, so a tree that marks a
 * controller coherent but has no ACP node is refused at boot.  Boards
 * without either keep the old non-coherent DMA.
 *
 * Only these registers are written and none is read: reading 0x400 and up
 * hangs the bus.
 */
static const struct {
	u32 off, val;
} zx279128s_acp_seq[] __initconst = {
	{ 0x80, 0x40000001 },
	{ 0x84, 0xbfffffff },
	{ 0x88, 0x1f0f1f0f },
	{ 0x78, 0x1f0f1f0f },
	{ 0x00, 0x0d000000 },
};

static int __init zx279128s_acp_init(void)
{
	struct device_node *np, *pcie;
	void __iomem *base;
	bool coherent = false;
	int i;

	for_each_compatible_node(pcie, NULL, "zte,zx279128s-pcie")
		if (of_property_read_bool(pcie, "dma-coherent"))
			coherent = true;

	np = of_find_compatible_node(NULL, NULL, "zte,zx279128s-acp");
	if (!np) {
		/* nothing marked coherent: keep the non-coherent behaviour */
		if (!coherent)
			return 0;
		panic("zx279128s: PCIe is dma-coherent but the ACP node is missing\n");
	}

	base = of_iomap(np, 0);
	of_node_put(np);
	/* the masters marked dma-coherent would corrupt memory */
	if (!base)
		panic("zx279128s: cannot map the ACP window\n");

	for (i = 0; i < ARRAY_SIZE(zx279128s_acp_seq); i++)
		writel(zx279128s_acp_seq[i].val, base + zx279128s_acp_seq[i].off);
	dsb(st);
	iounmap(base);

	pr_info("zx279128s: ACP window on, PCIe DMA is cache-coherent\n");
	return 0;
}
/* before customize_machine() creates the platform devices */
postcore_initcall(zx279128s_acp_init);

static const char *const zx279128s_dt_compat[] __initconst = {
	"zte,zx279128s",
	NULL,
};

DT_MACHINE_START(ZX279128S, "ZTE zx279128s (Device Tree)")
	.dt_compat	= zx279128s_dt_compat,
	/* Keep the L2 cache setup of the boot loader and the device tree */
	.l2c_aux_val	= 0,
	.l2c_aux_mask	= ~0,
MACHINE_END
