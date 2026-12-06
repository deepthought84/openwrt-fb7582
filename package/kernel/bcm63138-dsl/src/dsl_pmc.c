// SPDX-License-Identifier: GPL-2.0-only
/*
 * BCM63138 DSL power/reset over the PMB bus (mainline backend).
 *
 * Port of the BCM63138 path of Broadcom's GPL pmc_dsl.c (AVM GPL drop,
 * shared/opensource/pmc/impl1/pmc_dsl.c) to direct PMB-master access, using
 * the mainline helpers from <linux/reset/bcm63xx_pmb.h>. The DQM (PMC
 * firmware) path of the original is not used; its direct-PMB fallback does the
 * same zone power-up as mainline's drivers/pmdomain/bcm/bcm-pmb.c.
 *
 * Register layout from the GPL BPCM.h (63138 variant).
 */
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/reset/bcm63xx_pmb.h>
#include "bcm63138_dsl.h"
#include "dsl_pmc.h"

/* PMB devices on bus 0 (GPL pmc_drv.h, 63138 block) */
#define PMB_DEV_VDSL3_MIPS	21
#define PMB_DEV_VDSL3_CORE	22
#define PMB_DEV_VDSL3_AFEPLL	23

/* BPCM registers (byte offsets) */
#define BPCM_CAPABILITIES	0x04
#define  BPCM_CAP_NUM_ZONES	0xff
#define BPCM_SR_CONTROL		0x28	/* sr[7:0], gp[31:8] */
#define BPCM_MISC_CONTROL	0x30	/* vdsl_phy: ctl; vdsl_mips: see below */
#define BPCM_MISC_CONTROL2	0x34	/* second PHY MIPS core (63138 B0) */
#define BPCM_ZONE0		0x40
#define BPCM_ZONE_SIZE		0x10
#define BPCM_ZONE_CONTROL	0x00
/* zone control bits: GPL BPCM_PWR_ZONE_N_CONTROL, identical to mainline bcm-pmb.c */
#define  ZONE_DPG_CTL_EN	BIT(8)
#define  ZONE_PWR_DN_REQ	BIT(9)
#define  ZONE_PWR_UP_REQ	BIT(10)
#define  ZONE_MEM_PWR_CTL_EN	BIT(11)
#define  ZONE_BLK_RESET_ASSERT	BIT(12)
#define  ZONE_PWR_ON_STATE	BIT(26)	/* R/O */

#define SR_MASK			0xff
#define SR_GP_ALL		(0xffffffu << 8)

#define MIPS_POR_RESET_N	BIT(28)
#define MIPS_RESET_N		BIT(29)

/* AFE PLL BPCM (PLL_BPCM_REGS) */
#define PLL_RESETS		0x10
#define  PLL_RESETB		BIT(0)
#define  PLL_POST_RESETB	BIT(1)
#define PLL_LOOP1		0x28
#define  PLL_SSC_MODE		BIT(31)	/* used by the GPL code as "locked" */

#define PLL_LOCK_TIMEOUT_US	100000

static int rd(struct bcm_dsl *d, int dev, u32 off, u32 *v)
{
	return bpcm_rd(d->pmb, dev, off, v);
}

static int wr(struct bcm_dsl *d, int dev, u32 off, u32 v)
{
	return bpcm_wr(d->pmb, dev, off, v);
}

/* GPL PowerOnZone / mainline bcm_pmb_power_on_zone */
static int power_on_device(struct bcm_dsl *d, int dev)
{
	u32 cap, v;
	int i, ret;

	ret = rd(d, dev, BPCM_CAPABILITIES, &cap);
	if (ret)
		return ret;
	for (i = 0; i < (cap & BPCM_CAP_NUM_ZONES); i++) {
		u32 off = BPCM_ZONE0 + i * BPCM_ZONE_SIZE + BPCM_ZONE_CONTROL;

		ret = rd(d, dev, off, &v);
		if (ret)
			return ret;
		if (v & ZONE_PWR_ON_STATE)
			continue;
		v &= ~ZONE_PWR_DN_REQ;
		v |= ZONE_DPG_CTL_EN | ZONE_PWR_UP_REQ | ZONE_MEM_PWR_CTL_EN |
		     ZONE_BLK_RESET_ASSERT;
		ret = wr(d, dev, off, v);
		if (ret)
			return ret;
	}
	return 0;
}

static int sr_update(struct bcm_dsl *d, u32 clear, u32 set)
{
	u32 v;
	int ret = rd(d, PMB_DEV_VDSL3_CORE, BPCM_SR_CONTROL, &v);

	if (ret)
		return ret;
	v = (v & SR_MASK & ~clear) | set | SR_GP_ALL;
	return wr(d, PMB_DEV_VDSL3_CORE, BPCM_SR_CONTROL, v);
}

/* GPL pmc_dsl_clock_set() */
static int dsl_clock_set(struct bcm_dsl *d, bool on)
{
	u32 v;
	int ret;

	ret = sr_update(d, 0, 0x1);
	if (ret)
		return ret;
	ret = rd(d, PMB_DEV_VDSL3_CORE, BPCM_MISC_CONTROL, &v);
	if (ret)
		return ret;
	if (on)
		v |= 0x3;
	else
		v &= ~0x3;
	ret = wr(d, PMB_DEV_VDSL3_CORE, BPCM_MISC_CONTROL, v);
	if (ret)
		return ret;
	return sr_update(d, 0, 0x3);
}

/* GPL pmc_dsl_power_up() */
int dsl_pmc_power_up(struct bcm_dsl *d)
{
	ktime_t timeout;
	u32 v;
	int ret;

	/* 1) start the AFE PLL and wait for it */
	ret = rd(d, PMB_DEV_VDSL3_AFEPLL, PLL_RESETS, &v);
	if (ret)
		return ret;
	v |= PLL_RESETB | PLL_POST_RESETB;
	ret = wr(d, PMB_DEV_VDSL3_AFEPLL, PLL_RESETS, v);
	if (ret)
		return ret;

	/* the GPL code polls forever; we give up after 100 ms */
	timeout = ktime_add_us(ktime_get(), PLL_LOCK_TIMEOUT_US);
	for (;;) {
		ret = rd(d, PMB_DEV_VDSL3_AFEPLL, PLL_LOOP1, &v);
		if (ret)
			return ret;
		if (v & PLL_SSC_MODE)
			break;
		if (ktime_after(ktime_get(), timeout)) {
			dev_err(d->dev, "AFE PLL did not lock (loop1 %#x)\n", v);
			return -ETIMEDOUT;
		}
		usleep_range(50, 100);
	}

	/* 2) power on the VDSL core */
	ret = power_on_device(d, PMB_DEV_VDSL3_CORE);
	if (ret)
		return ret;
	/* 3) DSL clock */
	ret = dsl_clock_set(d, true);
	if (ret)
		return ret;
	/* 4) power on the PHY MIPS */
	ret = power_on_device(d, PMB_DEV_VDSL3_MIPS);
	udelay(100);
	return ret;
}

/* GPL pmc_dsl_core_reset() */
int dsl_pmc_core_reset(struct bcm_dsl *d)
{
	int ret = sr_update(d, 0x3, 0);

	if (ret)
		return ret;
	return sr_update(d, 0, 0x3);
}

/* GPL pmc_dsl_mipscore_enable(); individual RMW per reset bit as in the original */
int dsl_pmc_mips_ctl(struct bcm_dsl *d, int core, bool on)
{
	u32 off = core ? BPCM_MISC_CONTROL2 : BPCM_MISC_CONTROL;
	u32 first = on ? MIPS_POR_RESET_N : MIPS_RESET_N;
	u32 second = on ? MIPS_RESET_N : MIPS_POR_RESET_N;
	u32 v;
	int ret;

	ret = rd(d, PMB_DEV_VDSL3_MIPS, off, &v);
	if (ret)
		return ret;
	v = on ? v | first : v & ~first;
	ret = wr(d, PMB_DEV_VDSL3_MIPS, off, v);
	if (ret)
		return ret;
	ret = rd(d, PMB_DEV_VDSL3_MIPS, off, &v);
	if (ret)
		return ret;
	v = on ? v | second : v & ~second;
	return wr(d, PMB_DEV_VDSL3_MIPS, off, v);
}

/* AFE PLL channel config: BPCM words 0xb / 0xd (stock Bcm*AfePLLMdiv) */
#define AFEPLL_CH01_CFG		0x2c
#define AFEPLL_CH45_CFG		0x34

int dsl_pmc_afepll_rd(struct bcm_dsl *d, u32 *ch01, u32 *ch45)
{
	int ret = rd(d, PMB_DEV_VDSL3_AFEPLL, AFEPLL_CH01_CFG, ch01);

	return ret ? ret : rd(d, PMB_DEV_VDSL3_AFEPLL, AFEPLL_CH45_CFG, ch45);
}

int dsl_pmc_afepll_wr(struct bcm_dsl *d, u32 ch01, u32 ch45)
{
	int ret = wr(d, PMB_DEV_VDSL3_AFEPLL, AFEPLL_CH01_CFG, ch01);

	return ret ? ret : wr(d, PMB_DEV_VDSL3_AFEPLL, AFEPLL_CH45_CFG, ch45);
}
