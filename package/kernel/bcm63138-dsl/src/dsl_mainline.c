// SPDX-License-Identifier: GPL-2.0-only
/*
 * Mainline backend: device tree + reserved-memory.
 *
 * Device tree: see dts/bcm63138-dsl.dtsi. Two reserved regions:
 *   "phy"    upper 3 MiB of an 8 MiB page below 512 MiB (stock: 0x07d00000+0x300000)
 *   "lowmem" optional, below 16 MiB, bit 21 clear at start/end   - PHY's low-mem request
 *
 * PMB master is mapped with of_iomap(), unmapped via a devm action.
 * LMEM window 0x84000 (end of mainline AXI bus range); real size TO VERIFY.
 */
#include <linux/io.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include "bcm63138_dsl.h"
#include "dsl_pmc.h"

#define DSL_PHY_PAGE_SIZE	0x800000	/* LMEM word 3 of the 7.18 firmware */

static int ml_mips_ctl(struct bcm_dsl *d, int core, bool on)
{
	/* the second PHY MIPS only exists on 63138 B0 (stock: PHY rev 0xb0) */
	if (core && !of_property_read_bool(d->dev->of_node, "brcm,dual-phy-mips"))
		return -EOPNOTSUPP;
	return dsl_pmc_mips_ctl(d, core, on);
}

/* Serve the PHY's low-memory request from the "lowmem" reserved region. */
static int ml_alloc_lowmem(struct bcm_dsl *d, u32 size, u32 *phys)
{
	if (!d->lowmem) {
		dev_err(d->dev, "PHY wants %#x bytes low memory, no \"lowmem\" region\n", size);
		return -ENOMEM;
	}
	if (size > d->lowmem_size) {
		dev_err(d->dev, "PHY wants %#x bytes low memory, region has %#zx\n",
			size, d->lowmem_size);
		return -ENOMEM;
	}
	memset(d->lowmem, 0, size);	/* stock: dma_alloc_coherent memory is zeroed */
	*phys = d->lowmem_phys;
	return 0;
}

/* board AFE ids from DT: brcm,afe-ids = <id0 id1>; cfg1 stays at the driver default */
static int ml_afe_info(struct bcm_dsl *d, struct dsl_afe *a)
{
	u32 ids[2];
	int i, ret;

	ret = of_property_read_u32_array(d->dev->of_node, "brcm,afe-ids", ids, 2);
	if (ret)
		return ret;
	for (i = 0; i < 2; i++)
		a->id[i] = dsl_afe_id_valid(ids[i]) ? ids[i] : 0;
	return 0;
}

/* GPIO polarity comes from the DT flags: logical 1 = relay on / LD enabled */
static void ml_line_driver(struct bcm_dsl *d, bool relay, bool ld_on)
{
	if (d->gpio_relay)
		gpiod_set_value_cansleep(d->gpio_relay, relay);
	if (d->gpio_ld)
		gpiod_set_value_cansleep(d->gpio_ld, ld_on);
}

/*
 * Data path: the PTM/SAR side lives in the runner driver (bcm63138-runner, ptm0). It is told about
 * Showtime / link loss like bcmxtmcfg is by the stock driver (BcmXtm_SetInterfaceLinkInfo), looked up at
 * run time so this module also works without the runner driver.
 */
void bcm63138_runner_dsl_link(bool up, u32 us_kbps, u32 ds_kbps, int modulation);

static void ml_link_change(struct bcm_dsl *d, bool up, u32 us_kbps, u32 ds_kbps)
{
	typeof(&bcm63138_runner_dsl_link) fn = symbol_get(bcm63138_runner_dsl_link);

	if (!fn) {
		dev_info(d->dev, "no runner driver, link state not passed on\n");
		return;
	}
	fn(up, us_kbps, ds_kbps, d->modulation);
	symbol_put(bcm63138_runner_dsl_link);
}

static const struct dsl_backend ml_backend = {
	.name = "mainline",
	.power_up = dsl_pmc_power_up,
	.core_reset = dsl_pmc_core_reset,
	.mips_ctl = ml_mips_ctl,
	.alloc_lowmem = ml_alloc_lowmem,
	.afe_info = ml_afe_info,
	.line_driver = ml_line_driver,
	.afepll_rd = dsl_pmc_afepll_rd,
	.afepll_wr = dsl_pmc_afepll_wr,
	.link_change = ml_link_change,
};

static struct reserved_mem *ml_rmem(struct device *dev, const char *name)
{
	struct device_node *np;
	struct reserved_mem *rmem;
	int idx;

	idx = of_property_match_string(dev->of_node, "memory-region-names", name);
	if (idx < 0)
		return NULL;
	np = of_parse_phandle(dev->of_node, "memory-region", idx);
	if (!np)
		return NULL;
	rmem = of_reserved_mem_lookup(np);
	of_node_put(np);
	return rmem;
}

static void ml_iounmap(void *p)
{
	iounmap((void __iomem *)p);
}

static int bcm_dsl_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct reserved_mem *rmem;
	struct device_node *np;
	struct resource *res;
	struct bcm_dsl *d;
	int ret;

	d = devm_kzalloc(dev, sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;
	d->dev = dev;
	d->be = &ml_backend;

	d->regs = devm_platform_ioremap_resource_byname(pdev, "phy");
	if (IS_ERR(d->regs))
		return PTR_ERR(d->regs);
	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "lmem");
	d->lmem = devm_ioremap_resource(dev, res);
	if (IS_ERR(d->lmem))
		return PTR_ERR(d->lmem);
	d->lmem_size = resource_size(res);

	/* PHY SDRAM page (required) */
	rmem = ml_rmem(dev, "phy");
	if (!rmem)
		return dev_err_probe(dev, -ENODEV, "no \"phy\" memory-region\n");
	if (!dsl_phy_mem_ok(rmem->base, rmem->size, DSL_PHY_PAGE_SIZE, DSL_PHY_SDRAM_BIAS))
		return dev_err_probe(dev, -EINVAL,
				     "\"phy\" region %pa+%pa must cover page+5MiB..page+8MiB of an 8 MiB page below 512 MiB\n",
				     &rmem->base, &rmem->size);
	d->sdram_phys = rmem->base;
	d->sdram_size = rmem->size;
	d->sdram = devm_memremap(dev, rmem->base, rmem->size, MEMREMAP_WC);
	if (IS_ERR_OR_NULL(d->sdram))
		return dev_err_probe(dev, d->sdram ? PTR_ERR(d->sdram) : -ENXIO,
				     "\"phy\" region %pa+%pa is not reserved\n", &rmem->base, &rmem->size);
	dev_info(dev, "probe: phy %pa+%pa -> %px\n", &rmem->base, &rmem->size, d->sdram);

	/* low memory for the PHY's request (optional, only if the firmware asks) */
	rmem = ml_rmem(dev, "lowmem");
	if (rmem) {
		if (!dsl_lowmem_ok(rmem->base, rmem->size))
			return dev_err_probe(dev, -EINVAL,
					     "\"lowmem\" region %pa+%pa must be below 16 MiB with bit 21 clear\n",
					     &rmem->base, &rmem->size);
		d->lowmem_phys = rmem->base;
		d->lowmem_size = rmem->size;
		d->lowmem = devm_memremap(dev, rmem->base, rmem->size, MEMREMAP_WC);
		if (IS_ERR_OR_NULL(d->lowmem))	/* devm_memremap: -ENXIO when the range is System RAM */
			return dev_err_probe(dev, d->lowmem ? PTR_ERR(d->lowmem) : -ENXIO,
					     "\"lowmem\" region %pa+%pa is not reserved (inside the kernel image?)\n",
					     &rmem->base, &rmem->size);
		dev_info(dev, "probe: lowmem %pa+%pa -> %px\n", &rmem->base, &rmem->size, d->lowmem);
	}

	/*
	 * PMB master: shared with drivers/pmdomain/bcm/bcm-pmb.c (SATA domain).
	 * of_iomap() does not claim the region. Both drivers do single
	 * register transactions; a proper upstream version would add the DSL
	 * devices to bcm-pmb instead. TODO.
	 */
	np = of_parse_phandle(dev->of_node, "brcm,pmb", 0);
	if (!np)
		return dev_err_probe(dev, -ENODEV, "no brcm,pmb\n");
	d->pmb = of_iomap(np, 0);
	of_node_put(np);
	if (!d->pmb)
		return dev_err_probe(dev, -ENOMEM, "cannot map the PMB master\n");
	ret = devm_add_action_or_reset(dev, ml_iounmap, d->pmb);
	if (ret)
		return ret;

	/* stock driver: LD enabled at init, relay switched after PHY boot */
	d->gpio_ld = devm_gpiod_get_optional(dev, "gfast-ld", GPIOD_OUT_HIGH);
	if (IS_ERR(d->gpio_ld))	/* -EPROBE_DEFER without a GPIO controller driver */
		return dev_err_probe(dev, PTR_ERR(d->gpio_ld), "gfast-ld GPIO\n");
	d->gpio_relay = devm_gpiod_get_optional(dev, "ld-relay", GPIOD_OUT_LOW);
	if (IS_ERR(d->gpio_relay))
		return dev_err_probe(dev, PTR_ERR(d->gpio_relay), "ld-relay GPIO\n");

	d->fw_name = "adsl_phy.bin";
	of_property_read_string(dev->of_node, "firmware-name", &d->fw_name);

	d->irq = platform_get_irq(pdev, 0);
	if (d->irq < 0)
		return d->irq;

	ret = bcm_dsl_init(d);
	if (ret)
		return dev_err_probe(dev, ret, "init (irq %d)\n", d->irq);
	platform_set_drvdata(pdev, d);
	ret = bcm_dsl_sysfs_init(d);
	if (ret) {
		bcm_dsl_exit(d);
		return ret;
	}
	dev_info(dev, "BCM63138 DSL host driver (%s backend), PHY mem %pa+%#zx\n",
		 d->be->name, &d->sdram_phys, d->sdram_size);
	return 0;
}

static void bcm_dsl_remove(struct platform_device *pdev)
{
	struct bcm_dsl *d = platform_get_drvdata(pdev);

	bcm_dsl_exit(d);
}

static const struct of_device_id bcm_dsl_of_match[] = {
	{ .compatible = "brcm,bcm63138-dsl" },
	{ }
};
MODULE_DEVICE_TABLE(of, bcm_dsl_of_match);

static struct platform_driver bcm_dsl_driver = {
	.probe = bcm_dsl_probe,
	.remove = bcm_dsl_remove,
	.driver = {
		.name = "bcm63138-dsl",
		.of_match_table = bcm_dsl_of_match,
	},
};
module_platform_driver(bcm_dsl_driver);

MODULE_DESCRIPTION("BCM63138 DSL PHY host driver (open reimplementation)");
MODULE_LICENSE("GPL");
