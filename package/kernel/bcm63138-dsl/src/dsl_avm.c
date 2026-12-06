// SPDX-License-Identifier: GPL-2.0-only
/*
 * AVM backend: first test stage on the stock FRITZ!OS 7.18 kernel (4.1.38),
 * loaded *instead of* adsldd.ko (and without AVM's dsld running).
 *
 * Uses symbols the AVM kernel exports from Broadcom GPL code (AVM GPL drop):
 *   pmc_dsl_power_up/core_reset/mips_enable/mipscore_enable   (pmc_dsl.c)
 *   BcmMemReserveGetByName("adsl", ...)                         (plat-bcm setup.c)
 * Fixed addresses from GPL 63138_map_part.h / 63138_intr.h.
 */
#include <linux/dma-mapping.h>
#include <linux/fs.h>
#include <linux/io.h>
#include <linux/vmalloc.h>
#include <linux/module.h>
#include <linux/rcupdate.h>
#include <linux/slab.h>
#include <linux/platform_device.h>
#include "bcm63138_dsl.h"

#define AVM_DSLPHY_REGS_PHYS	0x80656000
#define AVM_DSLLMEM_PHYS	0x80700000
#define AVM_DSLLMEM_SIZE	0x84000		/* = mainline AXI window end, TO VERIFY */
#define AVM_INTERRUPT_ID_VDSL	72		/* ISR_TABLE2_OFFSET + 8 = GIC SPI 40 */

extern int pmc_dsl_power_up(void);
extern int pmc_dsl_core_reset(void);
extern int pmc_dsl_mips_enable(int flag);
extern int pmc_dsl_mipscore_enable(int flag, int core);
extern int BcmMemReserveGetByName(char *name, void **addr, unsigned int *size);
/* AVM board parameters (boardparms), exported by AVM's kernel */
extern int BpGetDslPhyAfeIds(unsigned int *ids);
extern int BpGetAFELDRelayGpio(unsigned short *gpio);
extern int BpGetIntAFELDPwrGpioAVM(unsigned short *gpio);
extern int BpGetIntAFELDPwrDslCtl(unsigned short *v);
extern int BpGetExtAFELDPwrDslCtl(unsigned short *v);
extern int BpGetAFEVR5P3PwrEnGpio(unsigned short *gpio);
extern int ReadBPCMRegister(int dev, int word, u32 *value);
extern int WriteBPCMRegister(int dev, int word, u32 value);
#define AVM_BPCM_AFEPLL		0x17
#define AVM_AFEPLL_CH01		0xb	/* word offsets */
#define AVM_AFEPLL_CH45		0xd
extern void kerSysSetGpioState(unsigned short gpio, int state);
extern char *prom_getenv(char *name);

#define AVM_PERF_CHIPID_PHYS	0xfffe8000

static int avm_hwrev(const char *name, int def)
{
	char *s = prom_getenv((char *)name);

	return s ? simple_strtoul(s, NULL, 10) : def;
}

/* stock BcmAdslCoreInit: G.fast LD pin polarity */
static int avm_ld_active(void)
{
	int sub = avm_hwrev("HWSubRevision", 1), rev = avm_hwrev("HWRevision", 0);

	return (sub < 3 ? rev == 0xe4 : sub == 2) ? 1 : 0;
}

static char *fw = "/etc/adsl/adsl_phy_anxa.bin";	/* path: no FW_LOADER in AVM's kernel */
module_param(fw, charp, 0444);
MODULE_PARM_DESC(fw, "PHY firmware file name (e.g. adsl_phy_anxa.bin: G.fast + VDSL2 incl. Annex B band plans)");

static struct platform_device *avm_pdev;

static int avm_power_up(struct bcm_dsl *d)
{
	return pmc_dsl_power_up() ? -EIO : 0;
}

static int avm_core_reset(struct bcm_dsl *d)
{
	return pmc_dsl_core_reset() ? -EIO : 0;
}

static int avm_mips_ctl(struct bcm_dsl *d, int core, bool on)
{
	if (core == 0)
		return pmc_dsl_mips_enable(on) ? -EIO : 0;
	return pmc_dsl_mipscore_enable(on, core) ? -EIO : 0;
}

/*
 * Stock BcmCoreAllocLowMem: coherent DMA memory with a 24-bit mask, must pass
 * dsl_lowmem_ok(); otherwise it grabs up to 16 x 256 KiB blocks until one fits
 * and frees the rest. Same idea here, freed automatically on unbind (devm).
 */
#define AVM_LOWMEM_TRIES	16
#define AVM_LOWMEM_BLOCK	0x40000

static int avm_alloc_lowmem(struct bcm_dsl *d, u32 size, u32 *phys)
{
	void *tried[AVM_LOWMEM_TRIES];
	dma_addr_t tried_pa[AVM_LOWMEM_TRIES];
	u32 sz = max_t(u32, size, AVM_LOWMEM_BLOCK);
	int i, n = 0, ret = -ENOMEM;

	if (d->lowmem && size <= d->lowmem_size) {	/* stock: reuse if big enough */
		memset(d->lowmem, 0, size);
		*phys = d->lowmem_phys;
		return 0;
	}
	if (dma_set_coherent_mask(d->dev, DMA_BIT_MASK(24)))
		return -EIO;

	for (i = 0; i < AVM_LOWMEM_TRIES; i++) {
		dma_addr_t pa;
		void *va = dmam_alloc_coherent(d->dev, sz, &pa, GFP_KERNEL);

		if (!va)
			break;
		if (dsl_lowmem_ok(pa, sz)) {
			d->lowmem = va;
			d->lowmem_phys = pa;
			d->lowmem_size = sz;
			*phys = pa;
			ret = 0;
			break;
		}
		tried[n] = va;
		tried_pa[n++] = pa;
	}
	while (n--)
		dmam_free_coherent(d->dev, sz, tried[n], tried_pa[n]);
	if (ret)
		dev_err(d->dev, "no low memory satisfying the PHY's placement rules\n");
	return ret;
}

/*
 * AVM's kernel has no CONFIG_FW_LOADER; the stock driver reads the file itself
 * (AdslFileLoadImage: filp_open + vfs_read). Same here, fw = absolute path.
 */
#define AVM_FW_MAX	(4 << 20)

static int avm_fw_get(struct bcm_dsl *d, const u8 **data, size_t *size)
{
	struct file *f;
	loff_t len;
	void *buf;
	int ret;

	f = filp_open(d->fw_name, O_RDONLY, 0);
	if (IS_ERR(f))
		return PTR_ERR(f);
	len = i_size_read(file_inode(f));
	if (len <= 0 || len > AVM_FW_MAX) {
		ret = -EFBIG;
		goto out;
	}
	buf = vmalloc(len);
	if (!buf) {
		ret = -ENOMEM;
		goto out;
	}
	ret = kernel_read(f, 0, buf, len);	/* 4.1 signature */
	if (ret != len) {
		vfree(buf);
		ret = ret < 0 ? ret : -EIO;
		goto out;
	}
	*data = buf;
	*size = len;
	ret = 0;
out:
	filp_close(f, NULL);
	return ret;
}

static void avm_fw_put(struct bcm_dsl *d, const u8 *data)
{
	vfree(data);
}

/* stock BcmXdslCoreGetAfeBoardId + the cfg0 part of BcmXdslCoreSendAfeInfo */
static int avm_afe_info(struct bcm_dsl *d, struct dsl_afe *a)
{
	unsigned int ids[2] = { 0, 0 };
	unsigned short v;
	void __iomem *perf;
	int i, ret;

	ret = BpGetDslPhyAfeIds(ids);
	for (i = 0; i < 2; i++)
		a->id[i] = dsl_afe_id_valid(ids[i]) ? ids[i] : 0;
	if (avm_hwrev("HWRevision", 0) == 0xe4)
		a->id[0] &= 0xfffc7fff;

	a->cfg0 = 0;
	if ((a->id[0] & 0x1e00000) == 0x800000 && !BpGetIntAFELDPwrDslCtl(&v) && v != 0)
		a->cfg0 |= 0x01;
	if ((a->id[1] & 0x1e00000) == 0x800000 && !BpGetExtAFELDPwrDslCtl(&v) && v != 3)
		a->cfg0 |= 0x10;
	/* cfg1 stays as configured (comes from the DSL config profile) */

	perf = ioremap(AVM_PERF_CHIPID_PHYS, 4);
	if (perf) {
		a->chip_id = readl(perf);
		iounmap(perf);
	}
	return ret ? -ENODEV : 0;
}

static void avm_line_driver(struct bcm_dsl *d, bool relay, bool ld_on)
{
	unsigned short gpio;
	int act = avm_ld_active();

	if (!BpGetAFELDRelayGpio(&gpio)) {
		dev_info(d->dev, "LD relay (bp gpio %#06x) %s\n", gpio, relay ? "on" : "off");
		kerSysSetGpioState(gpio, relay);
	}
	if (!BpGetIntAFELDPwrGpioAVM(&gpio)) {
		dev_info(d->dev, "G.fast LD pin (bp gpio %#06x) -> %d\n", gpio, ld_on ? act : !act);
		kerSysSetGpioState(gpio, ld_on ? act : !act);
	}
}

static void avm_ld_5v3(struct bcm_dsl *d)
{
	unsigned short gpio;

	if (BpGetAFEVR5P3PwrEnGpio(&gpio)) {
		dev_info(d->dev, "PHY: LD 5.3 V not configured\n");
		return;
	}
	dev_info(d->dev, "LD 5.3 V on (bp gpio %#06x)\n", gpio);
	kerSysSetGpioState(gpio, 1);
}

static int avm_afepll_rd(struct bcm_dsl *d, u32 *ch01, u32 *ch45)
{
	if (ReadBPCMRegister(AVM_BPCM_AFEPLL, AVM_AFEPLL_CH01, ch01) ||
	    ReadBPCMRegister(AVM_BPCM_AFEPLL, AVM_AFEPLL_CH45, ch45))
		return -EIO;
	return 0;
}

/*
 * Data path: AVM's bcmxtmcfg (Broadcom XTM config). Stock AdslConnectCb calls
 * BcmXtm_SetInterfaceLinkInfo(1 << ahifChanId, &info) on up / rate change / down; bcmxtmcfg then
 * creates the PTM connection and ptm0 itself. Port 0: single line, ahifChanId 0 (TODO: read it).
 */
struct avm_xtm_link_info {
	u32 state;		/* 1 = up, 2 = down */
	u32 us_bps, ds_bps;
	u32 type;		/* 0 not connected, 1 ATM, 2 PTM, 4 raw Ethernet */
};
extern int BcmXtm_SetInterfaceLinkInfo(u32 port_mask, struct avm_xtm_link_info *info);

/*
 * bcmxtmcfg reads line facts from the DSL driver's MIB through g_pfnAdslGetObjValue (stock:
 * BcmAdsl_GetObjectValue, whole MIB = dslVars + 0x12c8, 0x16e4 bytes). Without it, it sets the SAR
 * up for non-G.fast framing and received frames on a G.fast line are never completed (ptm0 rx 0).
 * Only the fields bcmxtmcfg reads are filled (offsets from its decompilation):
 *   [0xc24] line state, 5 = Showtime        (dslVars 0x1eec)
 *   [0x841] modulation, 7 VDSL2 / 8 G.fast  (dslVars 0x1b09 & 0xf)
 *   [0x8e0 + line * 0xf0] bit 2 DS G.inp, [0xf71] bit 7 ATM nitro, [0x16c4] CO4 vendor: 0 for now
 */
#define AVM_MIB_LEN		0x16e4
#define AVM_MIB_STATE		0xc24
#define AVM_MIB_MOD		0x841
#define AVM_MIB_SHOWTIME	5

extern int (*g_pfnAdslGetObjValue)(unsigned char line, char *obj, int obj_len, char *buf, long *len);
static struct bcm_dsl *avm_mib_dsl;

static int avm_get_obj_value(unsigned char line, char *obj, int obj_len, char *buf, long *len)
{
	struct bcm_dsl *d = READ_ONCE(avm_mib_dsl);

	if (!d || line != 0 || (obj && obj_len) || !buf || !len || *len < AVM_MIB_LEN)
		return -1;	/* only the whole MIB of line 0 */
	memset(buf, 0, AVM_MIB_LEN);
	buf[AVM_MIB_STATE] = READ_ONCE(d->link_up) ? AVM_MIB_SHOWTIME : 0;
	buf[AVM_MIB_MOD] = READ_ONCE(d->modulation);
	*len = AVM_MIB_LEN;
	return 0;
}

/*
 * AVM's DSL events (avm_event id 11, avm_event_id_dsl_get_arch_kernel), as the stock adsldd sends them
 * (AVM_BcmAdsl_SendShortStatusEvent / AVM_BcmAdsl_SendIfaceStatus): AVM's dsld waits for "showtime"
 * before it dials. The payload layout is AVM-private; the words below are the stock ones.
 *   short status: {11, 10, port, 0x14, 0, 0, 0x11, state | mode << 8, us kbit/s, ds kbit/s, reason}
 *                 state 6 showtime (mode 1 = VDSL2/G.fast), 0 down; reason 0x03000000 on rate change
 *   iface status: {11, 11, 0, 4, 0, 0, status}, status 0 = DSL driver present, 1 = gone
 */
struct _avm_event_id_mask;
extern struct _avm_event_id_mask *avm_event_build_id_mask(struct _avm_event_id_mask *m, int n, ...);
extern void *avm_event_source_register(char *name, struct _avm_event_id_mask *m,
				       void (*notify)(void *, int), void *ctx);
extern void avm_event_source_release(void *handle);
extern int avm_event_source_trigger(void *handle, int id, unsigned int len, void *data);

#define AVM_EV_DSL		11
#define AVM_EV_BUF		0x48	/* stock allocation, zeroed */
#define AVM_EV_SHOWTIME		6
#define AVM_EV_DOWN		0
#define AVM_EV_RATE_CHANGE	0x03000000u

static void *avm_ev_handle;
static bool avm_ev_up;

static void avm_ev_send(u32 *w, unsigned int len)
{
	/* the data must be kmalloc'ed; the event driver frees it */
	if (!avm_ev_handle || avm_event_source_trigger(avm_ev_handle, AVM_EV_DSL, len, w) < 0)
		pr_debug("bcm63138-dsl: AVM event not delivered\n");
}

static void avm_ev_iface(u32 status)
{
	u32 *w = kzalloc(AVM_EV_BUF, GFP_KERNEL);

	if (!w)
		return;
	w[0] = AVM_EV_DSL;
	w[1] = 11;
	w[3] = 4;
	w[6] = status;
	avm_ev_send(w, 0x1c);
}

static void avm_ev_short(u8 state, u8 mode, u32 us, u32 ds, u32 reason)
{
	u32 *w = kzalloc(AVM_EV_BUF, GFP_KERNEL);

	if (!w)
		return;
	w[0] = AVM_EV_DSL;
	w[1] = 10;
	w[2] = 0;		/* port */
	w[3] = 0x14;
	w[6] = 0x11;
	((u8 *)w)[0x1c] = state;
	((u8 *)w)[0x1d] = mode;
	w[8] = us;
	w[9] = ds;
	w[10] = reason;
	pr_info("bcm63138-dsl: AVM event state %u mode %u us %u ds %u reason %#x\n",
		state, mode, us, ds, reason);
	avm_ev_send(w, w[3] + 0x18);
}

/* dsld asks for the current state (stock AVM_BcmAdsl_NotifyEvent) */
static void avm_ev_notify(void *ctx, int id)
{
	if (id == AVM_EV_DSL)
		avm_ev_iface(0);
}

static void avm_ev_setup(struct bcm_dsl *d)
{
	u64 mask[4] = { 0 };

	avm_ev_handle = avm_event_source_register("avm_dsl_event_bcm63138",
			avm_event_build_id_mask((struct _avm_event_id_mask *)mask, 1, AVM_EV_DSL),
			avm_ev_notify, NULL);
	if (!avm_ev_handle) {
		dev_warn(d->dev, "avm_event_source_register failed, dsld will not see the line\n");
		return;
	}
	avm_ev_iface(0);
}

static void avm_ev_release(void)
{
	if (!avm_ev_handle)
		return;
	avm_ev_iface(1);
	avm_event_source_release(avm_ev_handle);
	avm_ev_handle = NULL;
}

static void avm_link_change(struct bcm_dsl *d, bool up, u32 us_kbps, u32 ds_kbps)
{
	bool xdsl2 = d->modulation == DSL_MOD_VDSL2 || d->modulation == DSL_MOD_GFAST;
	struct avm_xtm_link_info li = {
		.state = up ? 1 : 2,
		.us_bps = us_kbps * 1000,
		.ds_bps = ds_kbps * 1000,
		.type = up ? 2 : 0,
	};
	int ret;

	/* stock order: AVM event first, then the XTM link info (AdslConnectCb) */
	if (up)
		avm_ev_short(AVM_EV_SHOWTIME, xdsl2, us_kbps, ds_kbps, avm_ev_up ? AVM_EV_RATE_CHANGE : 0);
	else if (avm_ev_up)
		avm_ev_short(AVM_EV_DOWN, 0, 0, 0, 0);
	avm_ev_up = up;

	ret = BcmXtm_SetInterfaceLinkInfo(1u << 0, &li);

	if (ret)
		dev_warn(d->dev, "BcmXtm_SetInterfaceLinkInfo(%s) = %d\n", up ? "up" : "down", ret);
}

static int avm_afepll_wr(struct bcm_dsl *d, u32 ch01, u32 ch45)
{
	if (WriteBPCMRegister(AVM_BPCM_AFEPLL, AVM_AFEPLL_CH01, ch01) ||
	    WriteBPCMRegister(AVM_BPCM_AFEPLL, AVM_AFEPLL_CH45, ch45))
		return -EIO;
	return 0;
}

static const struct dsl_backend avm_backend = {
	.name = "avm-4.1",
	.power_up = avm_power_up,
	.core_reset = avm_core_reset,
	.mips_ctl = avm_mips_ctl,
	.alloc_lowmem = avm_alloc_lowmem,
	.fw_get = avm_fw_get,
	.fw_put = avm_fw_put,
	.afe_info = avm_afe_info,
	.line_driver = avm_line_driver,
	.ld_5v3 = avm_ld_5v3,
	.afepll_rd = avm_afepll_rd,
	.afepll_wr = avm_afepll_wr,
	.link_change = avm_link_change,
};

static int avm_dsl_probe(struct platform_device *pdev)
{
	struct bcm_dsl *d;
	void *virt;
	unsigned int size;
	int ret;

	d = devm_kzalloc(&pdev->dev, sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;
	d->dev = &pdev->dev;
	d->be = &avm_backend;
	d->fw_name = fw;
	d->irq = AVM_INTERRUPT_ID_VDSL;

	if (BcmMemReserveGetByName("adsl", &virt, &size)) {
		dev_err(d->dev, "no 'adsl' memory reservation\n");
		return -ENODEV;
	}
	d->sdram = virt;
	d->sdram_phys = virt_to_phys(virt);
	d->sdram_size = size;

	d->regs = devm_ioremap(d->dev, AVM_DSLPHY_REGS_PHYS, 0x1000);
	d->lmem = devm_ioremap(d->dev, AVM_DSLLMEM_PHYS, AVM_DSLLMEM_SIZE);
	if (!d->regs || !d->lmem)
		return -ENOMEM;
	d->lmem_size = AVM_DSLLMEM_SIZE;

	ret = bcm_dsl_init(d);
	if (ret)
		return ret;
	/* stock BcmAdslCoreInit: "Setting G.Fast LD driver to on" */
	{
		unsigned short gpio;

		if (!BpGetIntAFELDPwrGpioAVM(&gpio))
			kerSysSetGpioState(gpio, avm_ld_active());
	}
	platform_set_drvdata(pdev, d);
	/* the MIB getter for bcmxtmcfg, unless another DSL driver (stock adsldd) has set one */
	if (!g_pfnAdslGetObjValue) {
		WRITE_ONCE(avm_mib_dsl, d);
		g_pfnAdslGetObjValue = avm_get_obj_value;
	} else {
		dev_warn(d->dev, "g_pfnAdslGetObjValue already set, XTM gets no line facts\n");
	}
	avm_ev_setup(d);
	dev_info(d->dev, "BCM63138 DSL host driver (AVM backend), PHY mem %pa+%#x\n",
		 &d->sdram_phys, size);
	return 0;
}

/* devm resources (incl. the IRQ) are released when the driver unbinds */
static int avm_dsl_remove(struct platform_device *pdev)
{
	if (g_pfnAdslGetObjValue == avm_get_obj_value)
		g_pfnAdslGetObjValue = NULL;
	synchronize_rcu();	/* best effort: a caller inside avm_get_obj_value() may still run */
	WRITE_ONCE(avm_mib_dsl, NULL);
	bcm_dsl_exit(platform_get_drvdata(pdev));	/* reports link down first */
	avm_ev_release();
	return 0;
}

static struct platform_driver avm_dsl_driver = {
	.probe = avm_dsl_probe,
	.remove = avm_dsl_remove,	/* int-returning: 4.1 API */
	.driver = { .name = "bcm63138-dsl-avm" },
};

static int __init avm_dsl_init(void)
{
	int ret = platform_driver_register(&avm_dsl_driver);

	if (ret)
		return ret;
	avm_pdev = platform_device_register_simple("bcm63138-dsl-avm", -1, NULL, 0);
	if (IS_ERR(avm_pdev)) {
		platform_driver_unregister(&avm_dsl_driver);
		return PTR_ERR(avm_pdev);
	}
	return 0;
}

static void __exit avm_dsl_exit(void)
{
	platform_device_unregister(avm_pdev);
	platform_driver_unregister(&avm_dsl_driver);
}

module_init(avm_dsl_init);
module_exit(avm_dsl_exit);

MODULE_DESCRIPTION("BCM63138 DSL PHY host driver (open reimplementation, AVM test backend)");
MODULE_LICENSE("GPL");
