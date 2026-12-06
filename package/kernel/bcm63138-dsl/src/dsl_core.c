// SPDX-License-Identifier: GPL-2.0-only
/*
 * BCM63138 DSL PHY host driver - core: firmware load, PHY boot, rings, IRQ.
 *
 * Boot sequence mirrors what the stock driver does (re/NOTES.md):
 *   core reset -> load LMEM + SDRAM parts -> reserved marker -> low-mem request
 *   -> clear/fill host interface struct -> enable host IRQ -> start PHY MIPS
 *   -> wait for PHY to publish its ring descriptors (<= 500 ms)
 *   -> wait for status 0x116 "OEM data address" (<= 500 ms) -> ready for commands.
 */
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/string.h>
#include "bcm63138_dsl.h"
#include "dsl_cfg_7582.h"

#define DSL_RESERVED_MAGIC	0xdeadbeef

/* ---- memory ops for the ring code ---- */

static bool in_lmem(struct bcm_dsl *d, const void *p)
{
	return p >= (const void __force *)d->lmem &&
	       p < (const void __force *)d->lmem + d->lmem_size;
}

static void *dsl_xlat(void *ctx, u32 a)
{
	struct bcm_dsl *d = ctx;

	if ((a >> 24) == DSL_PHY_LMEM_SEG) {
		u32 off = a & 0xffffff;

		if (off + 4 > d->lmem_size)
			return NULL;
		return (void __force *)d->lmem + off;
	}
	if ((a & 0xf0000000) == 0x10000000) {
		u32 base = d->fw.phy_sdram_addr & ~(d->fw.page_size - 1);
		u32 off = a - base;	/* offset inside the page */

		if (a < base || off < d->page_off || off - d->page_off + 4 > d->sdram_size)
			return NULL;
		return d->sdram + (off - d->page_off);
	}
	return NULL;
}

static u32 dsl_rd32(void *ctx, const void *p)
{
	if (in_lmem(ctx, p))
		return __raw_readl((const void __iomem __force *)p);
	return READ_ONCE(*(const u32 *)p);
}

static void dsl_wr32(void *ctx, void *p, u32 v)
{
	if (in_lmem(ctx, p))
		__raw_writel(v, (void __iomem __force *)p);
	else
		WRITE_ONCE(*(u32 *)p, v);
}

static void dsl_barrier(void *ctx)
{
	/* original: DMB before publishing the write pointer */
	wmb();
}

/* ---- registers ---- */

static void dsl_irq_enable(struct bcm_dsl *d, bool on)
{
	unsigned long flags;
	u32 v;

	spin_lock_irqsave(&d->reg_lock, flags);
	v = readl(d->regs + DSL_REG_IRQ);
	/* don't write back pending W1C status bits by accident */
	v &= ~DSL_IRQ_STATUS;
	if (on)
		v |= DSL_IRQ_ENABLE;
	else
		v &= ~DSL_IRQ_ENABLE;
	writel(v, d->regs + DSL_REG_IRQ);
	spin_unlock_irqrestore(&d->reg_lock, flags);
}

/* ---- status handling ---- */

static void dsl_log_status(struct bcm_dsl *d, const u32 *w, int n)
{
	struct dsl_status_entry *e;
	unsigned long flags;

	spin_lock_irqsave(&d->log_lock, flags);
	e = &d->log[d->log_head++ % DSL_STATUS_LOG];
	e->ms = jiffies_to_msecs(jiffies);
	e->nwords = n;
	memcpy(e->w, w, min_t(size_t, n, ARRAY_SIZE(e->w)) * 4);
	d->status_count++;
	spin_unlock_irqrestore(&d->log_lock, flags);
}

static void dsl_cfg_request(struct bcm_dsl *d, u32 addr)
{
	u32 __iomem *p = (u32 __iomem __force *)dsl_xlat(d, addr);
	u32 req, w1, w2, w3, ch01, ch45;
	int ret;

	/* the whole 4-word block must be inside LMEM / PHY SDRAM */
	if (!p || !dsl_xlat(d, addr + 4 * (DSL_CFGREQ_WORDS - 1))) {
		dev_warn(d->dev, "config request at bad address %#x\n", addr);
		return;
	}
	req = be32_to_cpu((__force __be32)dsl_rd32(d, (void __force *)p));
	if (req & 1)
		return;		/* already done */
	req = (req & 0x7fffffff) >> 1;
	w1 = be32_to_cpu((__force __be32)dsl_rd32(d, (void __force *)(p + 1)));
	w2 = be32_to_cpu((__force __be32)dsl_rd32(d, (void __force *)(p + 2)));
	w3 = be32_to_cpu((__force __be32)dsl_rd32(d, (void __force *)(p + 3)));

	switch (req) {
	case DSL_CFGREQ_AHIF_STATE:
		if (!d->ahif_state) {
			d->ahif_state = addr + 4;
			d->ahif_mode = w1 == 0xfffffffe;
			dsl_wr32(d, (void __force *)(p + 1),
				 (__force u32)cpu_to_be32(w1 == 0xfffffffe));
		}
		break;
	case DSL_CFGREQ_LD_5V3:
		if (d->be->ld_5v3)
			d->be->ld_5v3(d);
		break;
	case DSL_CFGREQ_LD_RELAY:
		if (d->be->line_driver)
			d->be->line_driver(d, w3 != 1, w3 != 1);
		break;
	case DSL_CFGREQ_AFEPLL_RD:
	case DSL_CFGREQ_AFEPLL_WR:
		if (d->no_afepll) {
			dev_info(d->dev, "PHY AFE PLL request %u (%u/%u) acked only (no_afepll)\n",
				 req, w2, w3);
			break;
		}
		/* stock: deferred to a kernel thread; we run in the IRQ thread already */
		if (!d->be->afepll_rd || !d->be->afepll_wr) {
			dev_warn(d->dev, "PHY AFE PLL request %u: no backend support\n", req);
			break;
		}
		ret = d->be->afepll_rd(d, &ch01, &ch45);
		if (ret) {
			dev_warn(d->dev, "AFE PLL read failed (%d)\n", ret);
			break;
		}
		if (req == DSL_CFGREQ_AFEPLL_RD) {
			dsl_wr32(d, (void __force *)(p + 2), (__force u32)cpu_to_be32(ch01));
			dsl_wr32(d, (void __force *)(p + 3), (__force u32)cpu_to_be32(ch45));
			dev_info(d->dev, "AFE PLL read: ch01 %#010x ch45 %#010x\n", ch01, ch45);
			break;
		}
		ret = d->be->afepll_wr(d, dsl_afepll_ch01(ch01, w2), dsl_afepll_ch45(ch45, w3));
		dev_info(d->dev, "AFE PLL mdiv %u/%u: ch01 %#010x -> %#010x, ch45 %#010x -> %#010x (%d)\n",
			 w2, w3, ch01, dsl_afepll_ch01(ch01, w2), ch45, dsl_afepll_ch45(ch45, w3), ret);
		break;
	case DSL_CFGREQ_LD_BOOST:
		dev_info(d->dev, "PHY: LD power boost %s (not configured)\n", w3 == 1 ? "on" : "off");
		break;
	default:
		/* 4/5 ask for raw host memory access: not implemented (yet) */
		dev_warn(d->dev, "PHY config request %u (w1 %#x w3 %#x) not handled\n", req, w1, w3);
		break;
	}
	dev_dbg(d->dev, "config request %u done\n", req);
	wmb();
	dsl_wr32(d, (void __force *)p, (__force u32)cpu_to_be32(req << 1 | 1));
}

static void dsl_set_ahif(struct bcm_dsl *d, bool up);

static void dsl_link_down(struct bcm_dsl *d)
{
	bool was = d->link_up;

	d->link_bits = 0;
	WRITE_ONCE(d->link_up, false);
	if (was) {
		dsl_set_ahif(d, false);
		schedule_work(&d->link_work);
	}
}

/* stock XdslCoreSetAhifState(line, 1, up): writes 1 to the PHY's AHIF word, on up only in "mode" */
static void dsl_set_ahif(struct bcm_dsl *d, bool up)
{
	void *p;

	if (!d->ahif_state || (up && !d->ahif_mode))
		return;
	p = dsl_xlat(d, d->ahif_state);
	if (p)
		dsl_wr32(d, p, (__force u32)cpu_to_be32(1));
}

static void dsl_link_work(struct work_struct *w)
{
	struct bcm_dsl *d = container_of(w, struct bcm_dsl, link_work);
	bool up = READ_ONCE(d->link_up);

	if (!up && !d->link_reported)
		return;
	dev_info(d->dev, "link %s, us %u ds %u kbit/s\n", up ? "up" : "down", d->rate_us, d->rate_ds);
	if (d->be->link_change)
		d->be->link_change(d, up, up ? d->rate_us : 0, up ? d->rate_ds : 0);
	d->link_reported = up;
}

static void dsl_link_info(struct bcm_dsl *d, u32 code, u32 val)
{
	switch (code) {
	case DSL_INFO_MODULATION:
		d->modulation = dsl_mod_from_info(val);
		break;
	case DSL_INFO_US_RATE:
	case DSL_INFO_DS_RATE:
		if (code == DSL_INFO_US_RATE) {
			d->rate_us = val;
			d->link_bits |= 2;
		} else {
			d->rate_ds = val;
			d->link_bits |= 1;
		}
		if (d->link_bits == 3) {
			/* up, or a rate change while up: stock reports both */
			WRITE_ONCE(d->link_up, true);
			dsl_set_ahif(d, true);
			schedule_work(&d->link_work);
		}
		break;
	case DSL_INFO_RESET_A:
	case DSL_INFO_RESET_B:
		dsl_link_down(d);
		break;
	}
}

static int dsl_ovh_send(struct bcm_dsl *d, int line, const u8 *frame, unsigned int len)
{
	u32 c[4];
	int i = d->ovh_next;

	if (!d->ovh_buf[i] || len > DSL_OVH_FRAG_MAX)
		return -EINVAL;	/* TODO: fragment longer frames */
	memcpy(d->ovh_buf[i], frame, len);
	wmb();
	c[0] = (u32)line << DSL_LINE_SHIFT | DSL_CMD_SET_PARAM;
	c[1] = DSL_OVH_TX;
	c[2] = DSL_OVH_FIRST | (u32)d->ovh_seq << 16 | len;
	c[3] = d->ovh_phy[i] | DSL_KSEG1;
	d->ovh_seq++;
	d->ovh_next ^= 1;
	d->ovh_tx++;
	return bcm_dsl_send(d, c, 4);
}

/* frame from the CO; w[0] = 0x09 << 24 | seq << 16 | len, frame bytes follow as BE words */
static void dsl_ovh_rx(struct bcm_dsl *d, int line, const u32 *w, int n)
{
	u8 f[DSL_OVH_CNT_RESP_LEN];
	u32 len = w[0] & 0xffff, cnt[16] = { 0 };
	u8 b[4];
	int i;

	d->ovh_rx++;
	if (len < 4 || n < 2)
		return;
	for (i = 0; i < 4; i++)
		b[i] = w[1] >> (24 - 8 * i);
	if (b[2] == DSL_OVH_CMD_CNT && b[3] == 0x01) {
		/* TODO: real counters (stock fills words 8..14 from the PHY's G.997 data) */
		if (dsl_ovh_send(d, line, f, dsl_ovh_build_cnt_resp(f, cnt)))
			dev_warn_ratelimited(d->dev, "overhead counter response failed\n");
		return;
	}
	dev_dbg_ratelimited(d->dev, "overhead request %02x %02x not answered\n", b[2], b[3]);
}

static void dsl_handle_status(struct bcm_dsl *d, const u32 *w, int n)
{
	u32 code = dsl_status_code(w[0]);

	dsl_log_status(d, w, n);

	switch (code) {
	case DSL_STAT_OEM_DATA_ADDR:
		if (n >= 2)
			d->oem_data_addr = w[1];
		dev_info(d->dev, "PHY ready, OEM data at %#x\n", d->oem_data_addr);
		break;
	case DSL_STAT_LINK_DOWN:
		dsl_link_down(d);
		break;
	case DSL_STAT_CONN_INFO:
		if (n >= 3)
			dsl_link_info(d, w[1], w[2]);
		dev_dbg(d->dev, "conn info line %d code %#x val %#x\n",
			dsl_status_line(w[0]), n > 1 ? w[1] : 0, n > 2 ? w[2] : 0);
		break;
	case DSL_STAT_PARAM:
		if (n >= 3 && w[1] == DSL_OVH_RX)
			dsl_ovh_rx(d, dsl_status_line(w[0]), w + 2, n - 2);
		break;
	case DSL_STAT_DRV_CFG_REQ:
		if (n >= 2)
			dsl_cfg_request(d, w[1]);
		break;
	case DSL_STAT_RESET_REQ:
		dev_warn(d->dev, "PHY requests a reset (%#x)\n", n > 1 ? w[1] : 0);
		break;
	default:
		dev_dbg(d->dev, "status %#x (%d words)\n", code, n);
		break;
	}
}

static int dsl_drain_status(struct bcm_dsl *d)
{
	u32 *buf;
	int n, count = 0;

	buf = kmalloc_array(DSL_MAX_STATUS_WORDS, sizeof(u32), GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	while ((n = dsl_ring_read(&d->status_ring, buf, DSL_MAX_STATUS_WORDS)) != 0) {
		if (n < 0) {
			dev_warn_ratelimited(d->dev, "status ring corrupt, flushed\n");
			break;
		}
		dsl_handle_status(d, buf, n);
		count++;
	}
	kfree(buf);
	return count;
}

static irqreturn_t dsl_hardirq(int irq, void *data)
{
	struct bcm_dsl *d = data;
	u32 v;

	spin_lock(&d->reg_lock);
	v = readl(d->regs + DSL_REG_IRQ);
	writel(v, d->regs + DSL_REG_IRQ);	/* W1C ack, as the original */
	spin_unlock(&d->reg_lock);

	if (!d->booted) {
		/* first IRQ after MIPS start = PHY is alive */
		complete(&d->phy_booted);
		return IRQ_HANDLED;
	}
	return (v & DSL_IRQ_STATUS) ? IRQ_WAKE_THREAD : IRQ_HANDLED;
}

static irqreturn_t dsl_thread(int irq, void *data)
{
	struct bcm_dsl *d = data;

	/* like the original DPC: host IRQ off while draining, then recheck */
	for (;;) {
		dsl_irq_enable(d, false);
		dsl_drain_status(d);
		dsl_irq_enable(d, true);
		if (!dsl_ring_avail(&d->status_ring))
			break;
	}
	return IRQ_HANDLED;
}

/* ---- commands ---- */

int bcm_dsl_send(struct bcm_dsl *d, const u32 *words, u32 nwords)
{
	int ret, tries = 0;

	if (!d->booted)
		return -ENODEV;
	mutex_lock(&d->cmd_lock);
	while ((ret = dsl_ring_write(&d->cmd_ring, words, nwords)) == 0 && tries++ < 50)
		usleep_range(1000, 2000);	/* ring full: wait for the PHY */
	if (ret > 0)
		writel(1, d->regs + DSL_REG_DOORBELL);
	mutex_unlock(&d->cmd_lock);

	if (ret == 0)
		return -EBUSY;
	return ret < 0 ? -EFAULT : 0;
}

/* ---- boot ---- */

static int dsl_load_fw(struct bcm_dsl *d)
{
	const struct firmware *fw = NULL;
	const u8 *data;
	size_t size;
	struct dsl_fw_layout *l = &d->fw;
	u32 *rsv, img_off;
	int ret;

	if (d->be->fw_get) {
		ret = d->be->fw_get(d, &data, &size);
	} else {
		ret = request_firmware(&fw, d->fw_name, d->dev);
		if (!ret) {
			data = fw->data;
			size = fw->size;
		}
	}
	if (ret) {
		dev_err(d->dev, "cannot load %s: %d\n", d->fw_name, ret);
		return ret;
	}
	ret = dsl_fw_parse(data, size, l);
	if (ret) {
		dev_err(d->dev, "%s: bad image (%d)\n", d->fw_name, ret);
		ret = -EINVAL;
		goto out;
	}
	img_off = l->phy_sdram_addr & (l->page_size - 1);
	if (l->lmem_len > d->lmem_size || l->xface_off + DSL_XF_SIZE > d->lmem_size ||
	    img_off + l->sdram_footprint > l->page_size - 8) {
		dev_err(d->dev, "image does not fit (lmem %#x/%#zx, sdram %#x+%#x/%#x)\n",
			l->lmem_len, d->lmem_size, img_off, l->sdram_footprint, l->page_size);
		ret = -EINVAL;
		goto out;
	}

	/* like the stock driver: page = window base rounded down to the page size */
	if (!dsl_phy_mem_ok(d->sdram_phys, d->sdram_size, l->page_size, img_off)) {
		dev_err(d->dev, "PHY memory %pa+%#zx does not cover page+%#x..page+%#x (<512MiB)\n",
			&d->sdram_phys, d->sdram_size, img_off, l->page_size);
		ret = -EINVAL;
		goto out;
	}
	d->page_off = d->sdram_phys & (l->page_size - 1);
	d->shm_next = l->page_size - 0x20;	/* stock shareMemStart = page end - 0x20 */

	memcpy_toio(d->lmem, data + l->lmem_off, l->lmem_len);

	d->img_virt = d->sdram + (img_off - d->page_off);
	d->img_phys = d->sdram_phys - d->page_off + img_off;
	memcpy(d->img_virt, data + l->sdram_off, l->sdram_len);
	memset(d->img_virt + l->sdram_len, 0, l->sdram_footprint - l->sdram_len);

	/* reserved marker + boot counter in the last 8 bytes of the page */
	rsv = d->sdram + (l->page_size - 8 - d->page_off);
	if (rsv[0] != DSL_RESERVED_MAGIC) {
		rsv[0] = DSL_RESERVED_MAGIC;
		rsv[1] = 0;
	}

	dev_info(d->dev, "loaded %s: lmem %#x, sdram %#x (footprint %#x) at %#x, xface %#x\n",
		 d->fw_name, l->lmem_len, l->sdram_len, l->sdram_footprint,
		 d->img_phys, l->xface_off);
out:
	if (d->be->fw_get)
		d->be->fw_put(d, data);
	else
		release_firmware(fw);
	return ret;
}

static void dsl_lowmem_request(struct bcm_dsl *d)
{
	u16 type = swab16(__raw_readw(d->lmem + DSL_LMEM_LOWMEM_TYPE));
	u32 size = swab32(__raw_readl(d->lmem + DSL_LMEM_LOWMEM_ADDR));
	u32 phys;

	/* original condition: size != 0 && type > 7 (TODO: meaning of type) */
	if (!size || type <= 7)
		return;
	if (!d->be->alloc_lowmem || d->be->alloc_lowmem(d, size, &phys)) {
		dev_warn(d->dev, "PHY low-mem request type %u size %#x not served\n", type, size);
		return;
	}
	__raw_writel(swab32(phys | DSL_KSEG1), d->lmem + DSL_LMEM_LOWMEM_ADDR);
	dev_info(d->dev, "PHY low-mem request type %u size %#x -> %#x\n", type, size, phys);
}

static void dsl_setup_xface(struct bcm_dsl *d)
{
	void __iomem *xf = d->lmem + d->fw.xface_off;

	memset_io(xf, 0, DSL_XF_SIZE);
	__raw_writel(swab32(d->img_phys | DSL_KSEG1), xf + DSL_XF_SDRAM_BASE);
	/*
	 * The original writes its *host virtual* image address here
	 * ("gfcTable"). Unclear whether the PHY uses it; TODO verify on hardware.
	 */
	__raw_writel(swab32((u32)(uintptr_t)d->img_virt), xf + DSL_XF_GFC_TABLE);

	d->status_ring.hdr = (void __force *)(xf + DSL_XF_STATUS_RING);
	d->status_ring.ops = &d->mops;
	d->cmd_ring.hdr = (void __force *)(xf + DSL_XF_CMD_RING);
	d->cmd_ring.ops = &d->mops;
}

/*
 * PHY shared memory, top-down from the page end like the stock
 * AdslCoreSharedMemAlloc (the stock 0x103 block sits at page+0x7ffb40).
 */
static void *dsl_shm_alloc(struct bcm_dsl *d, u32 size, u32 *phy)
{
	u32 img_end = (d->fw.phy_sdram_addr & (d->fw.page_size - 1)) + d->fw.sdram_footprint;
	u32 off = (d->shm_next - size) & ~7u;

	if (size > d->shm_next || off < img_end || off < d->page_off)
		return NULL;
	d->shm_next = off;
	/* stock passes host physical addresses (| KSEG1), not PHY-side 0x10xxxxxx ones */
	*phy = (u32)d->sdram_phys + (off - d->page_off);
	return d->sdram + (off - d->page_off);
}

/*
 * Start the line like the stock BcmAdslCoreConnectionStart: xdslCfg
 * (0x106 param 0x19c, 4 BE words in shared memory), then 0x103 with the
 * capability structs in shared memory. Config = d->start_cfg / d->xdsl_cfg.
 */
int bcm_dsl_start_line(struct bcm_dsl *d, int line)
{
	u32 w[DSL_START_MAX_WORDS], size, i;
	int n, ret;

	if (!d->booted)
		return -ENODEV;
	mutex_lock(&d->cmd_lock);
	d->shm_next = d->shm_boot;	/* keep the boot-time blocks (AFE descriptor) */
	for (i = 0; i < 2; i++) {
		d->ovh_buf[i] = dsl_shm_alloc(d, DSL_OVH_FRAG_MAX, &d->ovh_phy[i]);
		if (!d->ovh_buf[i]) {
			ret = -ENOSPC;
			goto out;
		}
	}
	d->ovh_next = 0;

	size = dsl_start_shared_size(d->caps);
	if (size) {
		u32 sh_phy;
		void *sh = dsl_shm_alloc(d, size, &sh_phy);

		if (!sh) {
			ret = -ENOSPC;
			goto out;
		}
		dsl_start_build_shared(&d->start_cfg, d->caps, sh);
		n = dsl_start_build_cmd(&d->start_cfg, line, d->caps, sh_phy, w);
	} else {
		n = dsl_start_build_cmd(&d->start_cfg, line, d->caps, 0, w);
	}
	wmb();	/* shared data visible before the commands */
	mutex_unlock(&d->cmd_lock);

	{
		/* inline data: length word bit 24 set, the 4 words follow (stock capture) */
		u32 cfg[7] = { (u32)(line & 1) << DSL_LINE_SHIFT | DSL_CMD_SET_PARAM, 0x19c,
			       DSL_PARAM_INLINE | 0x10 };

		for (i = 0; i < 4; i++)
			cfg[3 + i] = d->xdsl_cfg[i];
		ret = bcm_dsl_send(d, cfg, 7);
		if (ret)
			return ret;
	}
	ret = bcm_dsl_send(d, w, n);
	if (!ret)
		dev_info(d->dev, "line %d start sent (%d words, caps %#x)\n", line, n, d->caps);
	return ret;
out:
	mutex_unlock(&d->cmd_lock);
	return ret;
}

/*
 * Stock AdslCoreHwReset after 0x116: AdslCoreSendFilterSNRMarginCmd,
 * BcmXdslCoreSendAfeInfo(1) (0x157 afe id, line-driver GPIOs, 0x106/0x16f
 * AFE descriptor). Diag header and PHY info (diag only) are left out.
 */
static int dsl_post_boot(struct bcm_dsl *d)
{
	u32 w[4], phy, val;
	void *p;
	int ret;

	d->shm_next = d->fw.page_size - 0x20;
	if (d->be->afe_info) {
		ret = d->be->afe_info(d, &d->afe);
		if (ret)
			dev_warn(d->dev, "no board AFE info (%d), using defaults\n", ret);
	}

	w[0] = DSL_CMD_SNR_FILTER;
	w[1] = 0xff;
	ret = bcm_dsl_send(d, w, 2);
	if (ret)
		return ret;

	if (dsl_afe_cmd_id(&d->afe, &val)) {
		w[0] = DSL_CMD_AFE_ID;
		w[1] = val;
		ret = bcm_dsl_send(d, w, 2);
		if (ret)
			return ret;
	}

	if (d->be->line_driver) {
		bool relay = d->caps & DSL_CAPS_AFE_ID0 ? (d->afe.cfg1 & 3) >> 1 : true;

		/* stock: LD pin to its inactive state in the AFE_ID0 case, active otherwise */
		d->be->line_driver(d, relay, !(d->caps & DSL_CAPS_AFE_ID0));
	}

	mutex_lock(&d->cmd_lock);
	p = dsl_shm_alloc(d, DSL_AFE_DESC_LEN, &phy);
	if (p)
		dsl_afe_build_desc(&d->afe, d->caps, p);
	d->shm_boot = d->shm_next;
	mutex_unlock(&d->cmd_lock);
	if (!p)
		return -ENOSPC;
	wmb();
	w[0] = DSL_CMD_SET_PARAM;
	w[1] = DSL_PARAM_AFE_DESC;
	w[2] = DSL_AFE_DESC_LEN;	/* no inline bit: w[3] points to the data */
	w[3] = phy | DSL_KSEG1;
	ret = bcm_dsl_send(d, w, 4);
	if (ret)
		return ret;
	{
		/* stock sends this right after the AFE info (diag setup?); verbatim from capture */
		u32 diag[5] = { DSL_CMD_DIAG, 0, 0x3f, 0x40, 0 };

		ret = bcm_dsl_send(d, diag, 5);
	}
	if (!ret)
		dev_info(d->dev, "AFE info sent: id %08x/%08x, desc id %08x, cfg %x/%x\n",
			 d->afe.id[0], d->afe.id[1], dsl_afe_desc_id(&d->afe, d->caps),
			 d->afe.cfg0, d->afe.cfg1);
	return ret;
}

/* stock BcmAdslCoreConnectionStop: {0x102, 0} */
int bcm_dsl_stop_line(struct bcm_dsl *d, int line)
{
	u32 w[2] = { (u32)(line & 1) << DSL_LINE_SHIFT | DSL_CMD_STOP, 0 };

	if (!d->booted)
		return -ENODEV;
	return bcm_dsl_send(d, w, 2);
}

int bcm_dsl_boot(struct bcm_dsl *d)
{
	unsigned long t;
	int ret;

	bcm_dsl_stop(d);

	ret = d->be->power_up(d);
	if (ret)
		return ret;
	ret = d->be->core_reset(d);
	if (ret)
		return ret;

	ret = dsl_load_fw(d);
	if (ret)
		return ret;
	dsl_lowmem_request(d);
	dsl_setup_xface(d);

	reinit_completion(&d->phy_booted);
	d->booted = false;
	d->ahif_state = 0;
	d->link_bits = 0;
	dsl_link_down(d);
	dsl_irq_enable(d, true);
	ret = d->be->mips_ctl(d, 0, true);
	if (ret)
		return ret;
	d->running = true;

	/* PHY signals with an IRQ and publishes the ring descriptors */
	wait_for_completion_timeout(&d->phy_booted, msecs_to_jiffies(DSL_BOOT_TIMEOUT_MS));
	t = jiffies + msecs_to_jiffies(DSL_BOOT_TIMEOUT_MS);
	while (!dsl_ring_ready(&d->status_ring) && time_before(jiffies, t))
		usleep_range(1000, 2000);
	if (!dsl_ring_ready(&d->status_ring)) {
		dev_err(d->dev, "PHY did not publish its rings\n");
		ret = -ETIMEDOUT;
		goto fail;
	}

	/* wait for status 0x116 by polling, IRQ thread not active yet */
	d->oem_data_addr = 0;
	t = jiffies + msecs_to_jiffies(DSL_OEM_TIMEOUT_MS);
	while (!d->oem_data_addr && time_before(jiffies, t)) {
		if (dsl_drain_status(d) <= 0)
			usleep_range(1000, 2000);
	}
	if (!d->oem_data_addr) {
		dev_err(d->dev, "no OEM data address from PHY\n");
		ret = -ETIMEDOUT;
		goto fail;
	}

	/* stock AdslCoreHwReset: PHY rev 0xb0 && caps & 0x80000 -> pmc_dsl_mipscore_enable(1, 1) */
	if (d->caps & DSL_CAPS_DUAL_MIPS) {
		ret = d->be->mips_ctl(d, 1, true);
		if (ret == -EOPNOTSUPP)
			ret = 0;
		else if (ret)
			goto fail;
		else
			dev_info(d->dev, "PHY MIPS core 1 started\n");
	}

	d->booted = true;
	ret = dsl_post_boot(d);
	if (ret)
		goto fail;
	dev_info(d->dev, "PHY booted\n");
	return 0;

fail:
	bcm_dsl_stop(d);
	return ret;
}

void bcm_dsl_stop(struct bcm_dsl *d)
{
	if (!d->running)
		return;
	dsl_irq_enable(d, false);
	dsl_link_down(d);
	/* stock XdslCoreDisableMipsCore: core 0, plus core 1 on PHY rev 0xb0 */
	d->be->mips_ctl(d, 0, false);
	d->be->mips_ctl(d, 1, false);
	d->booted = false;
	d->running = false;
}

int bcm_dsl_init(struct bcm_dsl *d)
{
	int ret;

	spin_lock_init(&d->reg_lock);
	spin_lock_init(&d->log_lock);
	mutex_init(&d->cmd_lock);
	/* defaults: the stock 7.18 anxa configuration read from the box (G.fast + VDSL2 B) */
	d->caps = DSL_CAPS_ANXA_7_18;
	memcpy(d->xdsl_cfg, xdsl_cfg_7582, sizeof(d->xdsl_cfg));
	d->start_cfg = start_7582;
	/* AFE defaults: 7582 values (board params + cfg profile byte 0x74 = 0x40) */
	d->afe.chip_id = 0x631380b0;
	d->afe.cfg1 = 3;
	init_completion(&d->phy_booted);
	INIT_WORK(&d->link_work, dsl_link_work);

	d->mops.xlat = dsl_xlat;
	d->mops.rd32 = dsl_rd32;
	d->mops.wr32 = dsl_wr32;
	d->mops.publish = dsl_barrier;
	d->mops.ctx = d;

	dsl_irq_enable(d, false);
	ret = devm_request_threaded_irq(d->dev, d->irq, dsl_hardirq, dsl_thread,
					IRQF_ONESHOT, "bcm63138-dsl", d);
	if (ret)
		return ret;
	bcm_dsl_debugfs_init(d);
	return 0;
}

void bcm_dsl_exit(struct bcm_dsl *d)
{
	bcm_dsl_stop(d);
	WRITE_ONCE(d->link_up, false);
	flush_work(&d->link_work);	/* the down report queued by bcm_dsl_stop() */
	dsl_link_work(&d->link_work);	/* no-op unless up is still reported */
	debugfs_remove_recursive(d->dbg);
}
