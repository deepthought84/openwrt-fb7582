// SPDX-License-Identifier: GPL-2.0
/*
 * BCM63138 runner (RDP) bring-up for mainline: test driver.
 *
 * Runs the same init sequence as FRITZ!OS's rdpa.ko system_data_path_init() (decompiled,
 * re/rdpa-dec2/system_data_path_init.c) on top of Broadcom's GPL data_path_init/rdd code (bcm/).
 * The RDP block must be in reset state before loading (PMB reset done by the test script,
 * see re/RUNNER-STUDY.md test 8).
 *
 * stage=1: map registers, print state only.
 * stage=2: + UBUS masters, data_path_init (microcode load, data structures), rdd setup,
 *          data_path_go (cores on), headroom message, BPM source ports.
 * stage=3: + rdp_post_init (UniMAC EMAC1 to SF2 on, EMAC0 off), CPU RX ring 0 (polled), dump
 *          received packets for poll_s seconds.
 * stage=4: + netdev "rdp%d": RX ring 0 with NAPI on runner interrupt 0, TX via rdd_cpu_tx_write_eth_packet
 *          to EMAC1. tag_port >= 0: strip the Broadcom tag on RX, insert one for that SF2 port on TX
 *          (standalone test without DSA).
 */
#include "rdp_compat.h"
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/reset/bcm63xx_pmb.h>
#include "rdd.h"
#include "data_path_init.h"
#include "rdp_drv_bpm.h"
#include "rdp_bpm.h"
#include "rdp_drv_bbh.h"
#include "hwapi_mac.h"
#include <linux/dma-mapping.h>
#include <linux/platform_device.h>
#include <linux/netdevice.h>
#include <linux/etherdevice.h>
#include <linux/interrupt.h>
#include <linux/sched.h>
#include <linux/sched/clock.h>
#include <linux/sched/task_stack.h>
#include <linux/panic_notifier.h>
#include <asm/irq_regs.h>
#include <linux/workqueue.h>
#include <linux/of_net.h>
#include <linux/rtnetlink.h>
#include <linux/math64.h>
#include <linux/unaligned.h>
#include <net/checksum.h>
#include <linux/of_mdio.h>
#include "flow.h"
#include <linux/phy.h>
#include <linux/of_address.h>

static int stage = 4;	/* 4: full data path (OpenWrt); 1-3: bring-up test stages */
module_param(stage, int, 0444);
static bool rx_cached = true;
module_param(rx_cached, bool, 0444);
static int tag_port = -1;
module_param(tag_port, int, 0644);	/* writable: fallback without DSA */
static int tx_count;	/* stage 3: test frames to send on LAN 2 during the RX poll (1 per second) */
module_param(tx_count, int, 0444);
static int poll_s = 20;
module_param(poll_s, int, 0444);

void __iomem *bcm63138_rdp_base;
extern struct device *rdp_dummy_dev;
extern void *bcm63138_tm_virt;
extern u32 bcm63138_tm_size;
extern void *bcm63138_rdpmem_virt;
extern phys_addr_t bcm63138_rdpmem_phys;
extern u32 bcm63138_rdpmem_size;
extern unsigned int bcm63138_runner_msg_timeouts;

static struct platform_device *rdp_pdev;
static S_DPI_CFG dpi_cfg;

#define RDP_SIZE	0x100000

/* RDP registers are big-endian as seen by the ARM (test 8) */
static u32 rdp_rd(u32 off)
{
	return ioread32be(bcm63138_rdp_base + off);
}

static void rdp_wr(u32 off, u32 val)
{
	iowrite32be(val, bcm63138_rdp_base + off);
}

#define RNR_REGS(r)	(0x99000 + (r) * 0x1000)

static void dump_runner(const char *when)
{
	int r, i;

	for (r = 0; r < 2; r++) {
		u32 b = RNR_REGS(r);
		u32 mpc[4], ppc[4];

		/* PROFILING_STS: agu_next_pc bits 0-12, curr_thread_num 16-20, idle 21 */
		for (i = 0; i < 4; i++) {
			mpc[i] = rdp_rd(b + 0xb0);
			ppc[i] = rdp_rd(b + 0x1b0);
			udelay(3);
		}
		pr_info("rdp %s: runner %d global_ctrl %08x int_ctrl %08x int_mask %08x\n", when, r,
			rdp_rd(b + 0x0), rdp_rd(b + 0x8), rdp_rd(b + 0xc));
		pr_info("rdp %s: runner %d main sts %08x %08x %08x %08x jmp %08x\n", when, r,
			mpc[0], mpc[1], mpc[2], mpc[3], rdp_rd(b + 0x150));
		pr_info("rdp %s: runner %d pico sts %08x %08x %08x %08x jmp %08x\n", when, r,
			ppc[0], ppc[1], ppc[2], ppc[3], rdp_rd(b + 0x154));
	}
}

static void dump_ubus(const char *when)
{
	int m;

	for (m = 0; m < 3; m++) {
		u32 b = 0xd2000 + m * 0x400;

		pr_info("rdp %s: ubus master %d en %08x req_cntrl %08x hp %08x\n", when, m + 1,
			rdp_rd(b), rdp_rd(b + 4), rdp_rd(b + 0xc));
	}
}

/* bcm_misc_hw_init_impl1.c rdp_enable_ubus_masters(), bit positions from rdp_ubus.h (LE layout):
 * REQ_CNTRL max_pkt_len 24-31, endian_mode 16-17 (LB = 1); HP hp_en 0, hp_comb 2,
 * hp_cnt_high 8-11, hp_cnt_total 16-19; EN en 0. */
static void rdp_enable_ubus_masters(void)
{
	static const struct { u8 high, total, comb; } hp[3] = { { 1, 2, 0 }, { 11, 13, 0 }, { 1, 6, 1 } };
	int m;

	for (m = 0; m < 3; m++) {
		u32 b = 0xd2000 + m * 0x400, v;

		v = rdp_rd(b + 4);
		v = (v & ~(0xffu << 24)) | (0x90u << 24);
		v = (v & ~(0x3u << 16)) | (1u << 16);
		rdp_wr(b + 4, v);

		v = rdp_rd(b + 0xc);
		v |= 1u << 0;
		if (hp[m].comb)
			v |= 1u << 2;
		v = (v & ~(0xfu << 8)) | (hp[m].high << 8);
		v = (v & ~(0xfu << 16)) | (hp[m].total << 16);
		rdp_wr(b + 0xc, v);

		rdp_wr(b, rdp_rd(b) | 1);
	}
}

/* runner_reserved_memory_get() (bcm_misc_hw_init_impl1.c): "tm" and "mc" reserved regions,
 * kernel linear-map addresses (regions are reserved without no-map), zeroed, sizes in MiB. */
static int get_reserved(const char *path, void **virt, u32 *phys, u32 *size)
{
	struct device_node *np = of_find_node_by_path(path);
	struct resource res;
	int rc;

	if (!np)
		return -ENODEV;
	rc = of_address_to_resource(np, 0, &res);
	of_node_put(np);
	if (rc)
		return rc;
	*phys = res.start;
	*size = resource_size(&res);
	*virt = NULL;
	return 0;
}

static int rdp_stage2(void)
{
	void *tm, *mc;
	u32 tm_phys, mc_phys, tm_size, mc_size;
	RDD_RATE_LIMIT_PARAMS budget = { 0, 0 };
	u32 rc;
	int i, j;

	if (get_reserved("/reserved-memory/rdp-tm@5a00000", &tm, &tm_phys, &tm_size) ||
	    get_reserved("/reserved-memory/rdp-mc@5200000", &mc, &mc_phys, &mc_size)) {
		pr_err("rdp: reserved memory missing\n");
		return -ENODEV;
	}
	/* mc directly below tm (data_path_init merges them): one write-combined mapping for both, so
	 * CPU writes (TX frames, tables) reach DRAM without cache maintenance. Both are no-map in the DT. */
	if (mc_phys + mc_size != tm_phys) {
		pr_err("rdp: mc/tm not contiguous\n");
		return -EINVAL;
	}
	bcm63138_rdpmem_virt = memremap(mc_phys, mc_size + tm_size, MEMREMAP_WC);
	if (!bcm63138_rdpmem_virt) {
		pr_err("rdp: memremap mc+tm failed\n");
		return -ENOMEM;
	}
	bcm63138_rdpmem_phys = mc_phys;
	bcm63138_rdpmem_size = mc_size + tm_size;
	mc = bcm63138_rdpmem_virt;
	tm = bcm63138_rdpmem_virt + mc_size;
	memset(mc, 0, mc_size + tm_size);
	wmb();
	pr_info("rdp: mc %08x+%u tm %08x+%u, write-combined at %px\n", mc_phys, mc_size, tm_phys, tm_size, mc);
	bcm63138_tm_virt = tm;
	bcm63138_tm_size = tm_size;

	rdp_enable_ubus_masters();
	dump_ubus("ubus on");

	/* S_DPI_CFG as filled by system_data_path_init(): mtu = system cfg +8 (1536),
	 * headroom = +4 (40) (live rdpa config), runner freq from the RDP PLL (700 MHz:
	 * 50 MHz * ndiv 140 / pdiv 2 / mdiv0 5, matches EVA's micro_sec_val 0x2bb),
	 * lp = UtilGetChipIsLP() = 0 (63138 with 2 CPUs online). */
	dpi_cfg.mtu_size = 1536;
	dpi_cfg.headroom_size = 40;
	dpi_cfg.runner_freq = 700;
	dpi_cfg.runner_tm_base_addr = (uintptr_t)tm;
	dpi_cfg.runner_tm_base_addr_phys = tm_phys;
	dpi_cfg.runner_tm_size = tm_size >> 20;
	dpi_cfg.runner_mc_base_addr = (uintptr_t)mc;
	dpi_cfg.runner_mc_base_addr_phys = mc_phys;
	dpi_cfg.runner_mc_size = mc_size >> 20;
	dpi_cfg.runner_lp = 0;

	rc = data_path_init(&dpi_cfg);
	pr_info("rdp: data_path_init rc %u (tm %uM mc %uM after adjust)\n", rc,
		dpi_cfg.runner_tm_size, dpi_cfg.runner_mc_size);
	if (rc)
		return -EIO;
	dump_runner("after init");

	/* system_data_path_init() after data_path_init, argument for argument */
	for (i = 0; i < 8; i++)
		rdd_interrupt_mask(0, 0);
	rdd_interrupt_mask(1, 0);
	for (i = 1; i < 0x11; i++) {
		rdd_wan_channel_set(i, 0, 0);
		rdd_wan_channel_rate_limiter_config(i, 0, 0);
	}
	rdd_wan_channel_set(0, 0, 0);
	rdd_wan_channel_rate_limiter_config(0, 0, 0);
	rdd_us_wan_flow_config(0, 0, 0, 1, 0, 0, 0);
	for (i = 0; i < 0x40; i++) {
		/* (reason, queue, dir, table index): disassembly 0x2e89c-0x2e8d8 */
		rdd_cpu_reason_to_cpu_rx_queue(i, 0, 1, 0);
		rdd_cpu_reason_to_cpu_rx_queue(i, 0, 0, 0);
		rdd_cpu_reason_to_cpu_rx_queue(i, 0, 0, 1);
	}
	for (i = 0; i < 8; i++)
		for (j = 1; j < 5; j++)
			rdd_eth_tx_queue_config(j, i, 0, 8, 0);
	rdd_policer_config(0, -1, &budget);
	/* runner_ext_sw enabled (live init_cfg): Broadcom switch port mapping */
	rdd_broadcom_switch_ports_mapping_table_config(2, 0);
	rdd_broadcom_switch_ports_mapping_table_config(3, 1);
	rdd_broadcom_switch_ports_mapping_table_config(4, 2);
	rdd_broadcom_switch_ports_mapping_table_config(5, 3);
	rdd_broadcom_switch_ports_mapping_table_config(6, 4);
	rdd_broadcom_switch_ports_mapping_table_config(7, 5);
	rdd_broadcom_switch_ports_mapping_table_config(8, 7);
	for (i = 0; i < 9; i++)
		rdd_lookup_ports_mapping_table_init(i, i);
	rdd_lookup_ports_mapping_table_init(0xb, 0xb);
	rdd_lookup_ports_mapping_table_init(0xd, 0xd);
	pr_info("rdp: rdd setup done, message timeouts so far %u\n", bcm63138_runner_msg_timeouts);

	rc = data_path_go();
	pr_info("rdp: data_path_go rc %u\n", rc);
	dump_runner("after go");

	rdd_ddr_headroom_size_config(40);
	pr_info("rdp: headroom message sent, message timeouts %u\n", bcm63138_runner_msg_timeouts);

	/* BPM source ports: 0xe, 0xf, 1 (GbE WAN emac0: wan_emac == emac0 -> 1), 2, 0 */
	fi_bl_drv_bpm_sp_enable(0xe, 1);
	fi_bl_drv_bpm_sp_enable(0xf, 1);
	fi_bl_drv_bpm_sp_enable(1, 1);
	fi_bl_drv_bpm_sp_enable(2, 1);
	fi_bl_drv_bpm_sp_enable(0, 1);
	return 0;
}

/* bcm_misc_hw_init_impl1.c rdp_post_init(): EMAC0 (GbE WAN) configured but rx/tx off,
 * EMAC1 (SF2 IMP port 8) on with backpressure towards the switch. */
static void rdp_post_init(void)
{
	mac_hwapi_init_emac(rdpa_emac0);
	mac_hwapi_set_unimac_cfg(rdpa_emac0, 1);
	mac_hwapi_set_rxtx_enable(rdpa_emac0, 0, 0);
	mac_hwapi_set_tx_max_frame_len(rdpa_emac0, 2048);

	mac_hwapi_init_emac(rdpa_emac1);
	mac_hwapi_set_unimac_cfg(rdpa_emac1, 1);
	mac_hwapi_set_rxtx_enable(rdpa_emac1, 1, 1);
	mac_hwapi_set_tx_max_frame_len(rdpa_emac1, 2048);
	mac_hwapi_set_backpressure_ext(rdpa_emac1, 1);
}

/* UniMAC (RDP+0xd4000): per-EMAC config at +0x1000*n, MIB at +0x6000+0x400*n, top/misc at
 * +0x7800+0x400*n (unimac_drv.h). Registers are big-endian like the rest of RDP. */
#define UMAC_CFG(n)	(0xd4000 + (n) * 0x1000)
#define UMAC_MIB(n)	(0xda000 + (n) * 0x400)
#define UMAC_TOP(n)	(0xdb800 + (n) * 0x400)

static void dump_emac(const char *when)
{
	int n;

	for (n = 0; n < 2; n++)
		pr_info("rdp %s: emac%d cmd %08x frm_len %08x top cfg %08x ext1 %08x ext2 %08x "
			"rx pkt %u byt %u bca %u mca %u fcs %u runt %u tx pkt %u byt %u\n", when, n,
			rdp_rd(UMAC_CFG(n) + 0x8), rdp_rd(UMAC_CFG(n) + 0x14),
			rdp_rd(UMAC_TOP(n)), rdp_rd(UMAC_TOP(n) + 4), rdp_rd(UMAC_TOP(n) + 8),
			rdp_rd(UMAC_MIB(n) + 0x28), rdp_rd(UMAC_MIB(n) + 0x2c), rdp_rd(UMAC_MIB(n) + 0x34),
			rdp_rd(UMAC_MIB(n) + 0x30), rdp_rd(UMAC_MIB(n) + 0x38), rdp_rd(UMAC_MIB(n) + 0x100),
			rdp_rd(UMAC_MIB(n) + 0xa8), rdp_rd(UMAC_MIB(n) + 0xe8));
}

static void dump_bbh_rx(const char *when)
{
	DRV_BBH_RX_COUNTERS c;
	int p;

	for (p = DRV_BBH_EMAC_0; p <= DRV_BBH_EMAC_1; p++) {
		memset(&c, 0, sizeof(c));
		fi_bl_drv_bbh_rx_get_counters(p, &c);
		pr_info("rdp %s: bbh rx port %d in %u short %u long %u crc %u congest %u no_bpm %u "
			"no_sbpm %u no_dma %u no_sdma %u\n", when, p, c.incoming_packets,
			c.too_short_error, c.too_long_error, c.crc_error, c.runner_congestion,
			c.no_bpm_bn_error, c.no_sbpm_sbn_error, c.no_dma_cd_error, c.no_sdma_cd_error);
	}
}

/*
 * CPU RX ring, our own replacement of rdp_cpu_ring.c (which needs Broadcom's FKB buffers).
 * Format from rdp_cpu_ring_defs.h / rdp_cpu_ring_inline.h (DSL_63138) and FRITZ!OS's
 * rdp_cpu_ring_create_ring_ex (re/rdpa-dec): 16-byte descriptors, big-endian words;
 * word2 = buffer phys address, bit 31 = ownership (0 runner, 1 host). The host takes a
 * descriptor when bit 31 is set, reads word0 (length 0-13, source port 14-18, flow id 20-31)
 * and word1 (reason 25-30), then hands the buffer back by writing the address with bit 31 clear.
 * The runner learns the ring from RING_DESCRIPTORS_TABLE (rdd_ring_init: entries, entry size,
 * interrupt bit, ring phys address).
 */
#define RX_RING_ID	0
/* CPU RX ring 0 size: 512 (Broadcom's NETDEV_CPU_RX_QUEUE_SIZE) overflowed in test 29 with threaded NAPI
 * (thread scheduled late while the core is busy: 38k ring drops, mostly ACKs). Default: the hardware maximum
 * (descriptor word 0 number_of_entries is 11 bits), 4 MiB of buffers. */
static unsigned int rx_entries = 2047;
module_param(rx_entries, uint, 0444);
#define RX_ENTRIES	rx_entries
#define RX_BUF_SIZE	2048

static __be32 *rx_ring;
static dma_addr_t rx_ring_phys;
static u8 *rx_bufs;
static dma_addr_t rx_bufs_phys;

/* rx_zc (stage 4, default): zero-copy RX. Every ring entry owns a page fragment with room for an skb
 * (NET_SKB_PAD headroom, RX_BUF_SIZE for the runner's DMA, skb_shared_info); a received frame's fragment
 * becomes the skb (napi_build_skb) and the entry gets a fresh fragment. rx_zc=0: one buffer area, frames
 * copied out (tests 16-30). */
static bool rx_zc;
module_param(rx_zc, bool, 0444);
/* Copy path: the CPU only reads the ring buffer, so its cache lines stay clean and the invalidate in
 * rx_sync_cpu() before the next read is enough; the second invalidate before giving the entry back
 * (rx_sync_dev) is redundant (test 33, rx_devsync=0). On this non-coherent A9 + PL310 every invalidated
 * line costs ~45 ns (test 32: 2.3 us for a 1.5 KB frame). */
static int rx_devsync;
module_param(rx_devsync, int, 0644);
#define RX_FRAG_SIZE	(SKB_DATA_ALIGN(NET_SKB_PAD + NET_IP_ALIGN + RX_BUF_SIZE) + \
			 SKB_DATA_ALIGN(sizeof(struct skb_shared_info)))
static void **rx_frag;
static dma_addr_t *rx_dma;
static u8 *rx_off;		/* headroom of each entry's fragment (runner writes the frame there) */
static unsigned long long rx_nomem;
/* test 32: 2 = NET_IP_ALIGN (IP header 4-byte aligned behind the 14/18-byte L2 header, as napi_alloc_skb
 * does in the copy path); takes effect for fragments handed out from now on */
static int rx_ip_align = NET_IP_ALIGN;
module_param(rx_ip_align, int, 0644);
/* rx_prof=1: time per RX step (ns, summed; writing resets) */
static int rx_prof;
static u64 rxp_n, rxp_new, rxp_sync, rxp_build, rxp_gro;
static int rx_prof_set(const char *val, const struct kernel_param *kp)
{
	rxp_n = rxp_new = rxp_sync = rxp_build = rxp_gro = 0;
	return param_set_int(val, kp);
}
static int rx_prof_get(char *buf, const struct kernel_param *kp)
{
	u64 n = rxp_n ? rxp_n : 1;

	return sysfs_emit(buf, "rx_prof %d n %llu avg_ns new %llu sync %llu build %llu gro %llu ip_align %d zc %d devsync %d\n", rx_prof,
			  rxp_n, div64_u64(rxp_new, n), div64_u64(rxp_sync, n), div64_u64(rxp_build, n),
			  div64_u64(rxp_gro, n), rx_ip_align, rx_zc, rx_devsync);
}
static const struct kernel_param_ops rx_prof_ops = { .set = rx_prof_set, .get = rx_prof_get };
module_param_cb(rx_prof, &rx_prof_ops, &rx_prof, 0644);

static dma_addr_t rx_addr(unsigned int head)
{
	return rx_zc ? rx_dma[head] : rx_bufs_phys + head * RX_BUF_SIZE;
}

/* new fragment for entry head; false if none (the entry keeps its old buffer) */
static bool rx_frag_new(unsigned int head, bool napi)
{
	void *f = napi ? napi_alloc_frag(RX_FRAG_SIZE) : netdev_alloc_frag(RX_FRAG_SIZE);
	unsigned int off = NET_SKB_PAD + (rx_ip_align == 2 ? 2 : 0);
	dma_addr_t a;

	if (!f)
		return false;
	a = dma_map_single(rdp_dummy_dev, f + off, RX_BUF_SIZE, DMA_FROM_DEVICE);
	if (dma_mapping_error(rdp_dummy_dev, a)) {
		skb_free_frag(f);
		return false;
	}
	rx_frag[head] = f;
	rx_dma[head] = a;
	rx_off[head] = off;
	return true;
}

static void rx_sync_cpu(unsigned int head, unsigned int len)
{
	if (rx_cached)
		dma_sync_single_for_cpu(rdp_dummy_dev, rx_bufs_phys + head * RX_BUF_SIZE, len, DMA_FROM_DEVICE);
}

static void rx_sync_dev(unsigned int head, unsigned int len)
{
	if (rx_cached)
		dma_sync_single_for_device(rdp_dummy_dev, rx_bufs_phys + head * RX_BUF_SIZE, len, DMA_FROM_DEVICE);
}

static int rx_ring_create(void)
{
	int i;
	u32 rc;

	rx_entries = clamp(rx_entries, 16u, 2047u);
	rx_ring = dma_alloc_coherent(rdp_dummy_dev, RX_ENTRIES * 16, &rx_ring_phys, GFP_KERNEL);
	if (stage < 4)
		rx_zc = false;	/* stage 3 polls rx_bufs directly */
	if (rx_zc) {
		rx_frag = kcalloc(RX_ENTRIES, sizeof(*rx_frag), GFP_KERNEL);
		rx_dma = kcalloc(RX_ENTRIES, sizeof(*rx_dma), GFP_KERNEL);
		rx_off = kcalloc(RX_ENTRIES, sizeof(*rx_off), GFP_KERNEL);
		if (!rx_ring || !rx_frag || !rx_dma || !rx_off)
			return -ENOMEM;
		for (i = 0; i < RX_ENTRIES; i++)
			if (!rx_frag_new(i, false))
				return -ENOMEM;
		rx_bufs = (u8 *)1;	/* not used with rx_zc */
	} else if (rx_cached) {
		/* cached buffers, one streaming mapping for the whole area; per-entry syncs in rx_sync_*() */
		rx_bufs = kzalloc(RX_ENTRIES * RX_BUF_SIZE, GFP_KERNEL);
		if (rx_bufs) {
			rx_bufs_phys = dma_map_single(rdp_dummy_dev, rx_bufs, RX_ENTRIES * RX_BUF_SIZE, DMA_FROM_DEVICE);
			if (dma_mapping_error(rdp_dummy_dev, rx_bufs_phys)) {
				kfree(rx_bufs);
				rx_bufs = NULL;
			}
		}
	} else {
		rx_bufs = dma_alloc_coherent(rdp_dummy_dev, RX_ENTRIES * RX_BUF_SIZE, &rx_bufs_phys, GFP_KERNEL);
		if (rx_bufs)
			memset(rx_bufs, 0, RX_ENTRIES * RX_BUF_SIZE);
	}
	if (!rx_ring || !rx_bufs)
		return -ENOMEM;
	memset(rx_ring, 0, RX_ENTRIES * 16);
	for (i = 0; i < RX_ENTRIES; i++)
		rx_ring[i * 4 + 2] = cpu_to_be32(rx_addr(i) & 0x7fffffff);
	wmb();
	/* rdd_ring_init(ring, unused, ring phys, entries, entry size, interrupt id, unused) */
	rc = rdd_ring_init(RX_RING_ID, 0, rx_ring_phys, RX_ENTRIES, 16, RX_RING_ID, 0);
	pr_info("rdp: rx ring %d: %d entries at %pad, %s, rdd rc %u\n", RX_RING_ID, RX_ENTRIES, &rx_ring_phys,
		rx_zc ? "zero-copy page fragments" : "copy from one buffer area", rc);
	/* Stock (bcmenet_runner.c) configures RX interrupt coalescing at 500us / 32 packets. This both
	 * sets the per-ring policy AND starts the runner's coalescing flush-timer task
	 * (CPU_RX_INTERRUPT_COALESCING_THREAD, number 39). Without this
	 * call the driver still saw rare RX stalls (2026-12-26: enable=1, sts=0, frame present, NAPI idle);
	 * with it a 14.5 min soak was clean. Why it helps is not proven: interrupts were already arriving
	 * at ~6000/s without it, so the runner was not simply holding back partial batches. */
	{
		u32 icrc = rdd_cpu_rx_interrupt_coalescing_config(RX_RING_ID, 500, 32);

		pr_info("rdp: rx interrupt coalescing ring %d: timeout=500us max_pkt=32 rc=%u\n",
			RX_RING_ID, icrc);
	}
	return rc ? -EIO : 0;
}

static void dump_ring_desc(const char *when)
{
	u32 b = 0x7500 + RX_RING_ID * 16;	/* RUNNER_COMMON_0_OFFSET (0) + RING_DESCRIPTORS_TABLE_ADDRESS */

	pr_info("rdp %s: ring desc %08x %08x %08x %08x\n", when,
		rdp_rd(b), rdp_rd(b + 4), rdp_rd(b + 8), rdp_rd(b + 12));
}

void bcm63138_runner_dma_clean(void *buf, unsigned int len)
{
	uintptr_t va = (uintptr_t)buf, vb = (uintptr_t)bcm63138_rdpmem_virt;

	/* write-combined runner memory: only drain the write buffers (dsb + PL310 sync) */
	if (vb && va >= vb && va < vb + bcm63138_rdpmem_size) {
		wmb();
		return;
	}
	/* linear-map buffer (BPM area in the "tm" reserved region): map/unmap for the device
	 * cleans L1 and the PL310 outer cache */
	dma_addr_t a = dma_map_single(rdp_dummy_dev, buf, len, DMA_TO_DEVICE);

	if (!dma_mapping_error(rdp_dummy_dev, a))
		dma_unmap_single(rdp_dummy_dev, a, len, DMA_TO_DEVICE);
}

/*
 * TX test frame to the host on box port LAN 2 (SF2 port 1), sent through rdd_cpu_tx_write_eth_packet
 * (BPM buffer, egress-port command, EMAC1, queue 0: the path Broadcom's CFE uses on the 63138).
 * The frame carries a Broadcom ingress tag for the SF2 IMP (tag_brcm.c layout: opcode 1, destination
 * port map bit 1) and is otherwise inert: locally administered source MAC, IEEE "local experimental"
 * ethertype 0x88b5, ASCII payload.
 */
static const u8 tx_dst[6] = { 0x10, 0x66, 0x6a, 0xe7, 0xd3, 0x50 };	/* host eth0 (seen in test 14) */
static const u8 tx_src[6] = { 0x02, 0x63, 0x13, 0x80, 0x00, 0x01 };	/* locally administered */

static void tx_test_frame(unsigned int n)
{
	u8 f[64];
	u32 rc, q;

	memset(f, 0, sizeof(f));
	memcpy(f, tx_dst, 6);
	memcpy(f + 6, tx_src, 6);
	f[12] = 0x20;		/* Broadcom tag: opcode 1 (bits 31-29), TC 0 */
	f[13] = 0x00;
	f[14] = 0x00;
	f[15] = 1 << 1;		/* destination port map: SF2 port 1 */
	f[16] = 0x88;
	f[17] = 0xb5;
	snprintf((char *)f + 18, sizeof(f) - 18, "bcm63138-runner tx %u", n);
	rc = rdd_cpu_tx_write_eth_packet(f, sizeof(f), BL_LILAC_RDD_EMAC_ID_1, 0, BL_LILAC_RDD_QUEUE_0);
	q = 0x18a00 + (BL_LILAC_RDD_EMAC_ID_1 * 8 - 8) * 16;	/* ETH_TX_QUEUES_TABLE, EMAC1 queue 0 */
	pr_info("rdp tx #%u: rc %u, emac1 queue 0 desc %08x %08x %08x %08x, emac1 tx pkt %u\n", n, rc,
		rdp_rd(q), rdp_rd(q + 4), rdp_rd(q + 8), rdp_rd(q + 12), rdp_rd(UMAC_MIB(1) + 0xa8));
}

static void rx_poll(int seconds)
{
	unsigned long end = jiffies + seconds * HZ, next_dump = jiffies + HZ;
	unsigned long next_tx = jiffies + 2 * HZ;
	unsigned int head = 0, got = 0, sent = 0;

	while (time_before(jiffies, end)) {
		if (sent < tx_count && time_after(jiffies, next_tx)) {
			tx_test_frame(++sent);
			next_tx = jiffies + HZ;
		}
		__be32 *d = &rx_ring[head * 4];
		u32 w0, w1, w2, w3, len;
		u8 *buf;

		if (!(be32_to_cpu(READ_ONCE(d[2])) & 0x80000000)) {
			if (time_after(jiffies, next_dump)) {
				dump_emac("poll");
				dump_ring_desc("poll");
				next_dump = jiffies + 5 * HZ;
			}
			msleep(5);
			continue;
		}
		rmb();
		w0 = be32_to_cpu(d[0]);
		w1 = be32_to_cpu(d[1]);
		w2 = be32_to_cpu(d[2]);
		w3 = be32_to_cpu(d[3]);
		len = w0 & 0x3fff;
		buf = rx_bufs + head * RX_BUF_SIZE;
		rx_sync_cpu(head, RX_BUF_SIZE);
		got++;
		if (got <= 24) {
			pr_info("rdp rx #%u slot %u: w %08x %08x %08x %08x len %u src %u flow %u reason %u\n",
				got, head, w0, w1, w2, w3, len, (w0 >> 14) & 0x1f, w0 >> 20,
				(w1 >> 25) & 0x3f);
			if ((w2 & 0x7fffffff) != rx_bufs_phys + head * RX_BUF_SIZE)
				pr_info("rdp rx: buffer address changed (expected %08x)\n",
					(u32)(rx_bufs_phys + head * RX_BUF_SIZE));
			print_hex_dump(KERN_INFO, "rdp rx: ", DUMP_PREFIX_OFFSET, 16, 1, buf,
				min_t(u32, len ? len : 64, 96), false);
		}
		memset(buf, 0, 128);
		d[0] = 0;
		d[1] = 0;
		d[3] = 0;
		wmb();
		rx_sync_dev(head, RX_BUF_SIZE);
		d[2] = cpu_to_be32((rx_bufs_phys + head * RX_BUF_SIZE) & 0x7fffffff);
		head = (head + 1) % RX_ENTRIES;
	}
	pr_info("rdp: rx poll done, %u packets in %d s, %u test frames sent\n", got, seconds, sent);
}

static void dump_rdd_counters(const char *when)
{
	BL_LILAC_RDD_VARIOUS_COUNTERS_DTE v;
	BL_LILAC_RDD_BRIDGE_PORT_PM_COUNTERS_DTE pm;
	u32 rc;
	int p;

	memset(&v, 0, sizeof(v));
	rc = rdd_various_counters_get(rdpa_dir_us, 0x1ffffff, 0, &v);
	pr_info("rdp %s: us various rc %u l2proto %u fw %u acl_oui %u acl_l2 %u acl_l3 %u dmac_nonrouter %u "
		"ethflow %u sa_miss %u da_miss %u sa_act %u da_act %u fwd_matrix %u conn %u iptv %u "
		"vlan_sw %u ingress_flt %u ip_valid %u %u emac_lb %u tpid %u dslite %u subnet %u\n",
		when, rc, v.invalid_layer2_protocol_drop, v.firewall_drop, v.acl_oui_drop, v.acl_l2_drop,
		v.acl_l3_drop, v.dst_mac_non_router_drop, v.eth_flow_action_drop, v.sa_lookup_failure_drop,
		v.da_lookup_failure_drop, v.sa_action_drop, v.da_action_drop,
		v.forwarding_matrix_disabled_drop, v.connection_action_drop, v.iptv_layer3_drop,
		v.vlan_switching_drop, v.ingress_filters_drop[0], v.ip_validation_filter_drop[0],
		v.ip_validation_filter_drop[1], v.emac_loopback_drop, v.tpid_detect_drop,
		v.dual_stack_lite_congestion_drop, v.invalid_subnet_ip_drop);
	print_hex_dump(KERN_INFO, "rdp us various: ", DUMP_PREFIX_OFFSET, 32, 2, &v, sizeof(v), false);
	for (p = 1; p <= 12; p++) {
		if (p == 10 || p == 11)
			continue;
		memset(&pm, 0, sizeof(pm));
		rc = rdd_bridge_port_pm_counters_get(p, 0, &pm);
		pr_info("rdp %s: bridge port %d rc %u rx %u tx %u bpm_cong %u filtered %u tx_discard %u\n",
			when, p, rc, pm.rx_valid, pm.tx_valid, pm.error_rx_bpm_congestion,
			pm.bridge_filtered_packets, pm.bridge_tx_packets_discard);
	}
}

/* Runner SRAM (RDP +0 .. +0x80000: common/private/instruction/context/prediction memories of
 * both runners) copied to the rdp-snap reserved region, header "RDPSNAP1" + size at +0x80000. */
static void rdp_snapshot(void)
{
	void *dst = memremap(0x07e00000, 0x100000, MEMREMAP_WC);
	u32 i;

	if (!dst) {
		pr_err("rdp: snapshot region not mappable\n");
		return;
	}
	for (i = 0; i < 0x80000; i += 4)
		*(u32 *)(dst + i) = readl(bcm63138_rdp_base + i);	/* raw bytes as in memory */
	memcpy(dst + 0x80000, "RDPSNAP2", 8);
	*(u32 *)(dst + 0x80008) = 0x80000;
	/* IH registers (RDP +0xd0000, lookup/parser/general configuration, no read side effects;
	 * FRITZ!OS's were read the same way) at +0x81000 */
	for (i = 0; i < 0x1000; i += 4)
		*(u32 *)(dst + 0x81000 + i) = readl(bcm63138_rdp_base + 0xd0000 + i);
	wmb();	/* write-combined (uncached) mapping: no L1/L2 flush needed */
	memunmap(dst);
	pr_info("rdp: SRAM snapshot written to 0x07e00000\n");
}

/* ---- stage 4: network device ---- */
struct rdp_net {
	struct net_device *ndev;
	struct napi_struct napi;	/* drains the runner's CPU RX ring */
	struct napi_struct fwd_napi;	/* rx_split: GRO, bridge/stack and TX of the frames queued by napi */
	struct sk_buff_head fwdq;	/* napi -> fwd_napi */
	struct sk_buff_head fwd_work;	/* private to fwd_napi */
	unsigned int head;
	int irq;
	spinlock_t tx_lock;
	u8 txbuf[2048];
};

static struct rdp_net *rnet;

/* RX-stall diagnosis instrumentation (read-only; 2026-12-25). Non-atomic counters: an occasional
 * SMP miscount is fine for diagnosis. Nothing here alters the datapath. */
static u64 dbg_poll_calls, dbg_complete, dbg_recheck_true, dbg_recheck_sched, dbg_budget_hit, dbg_isr, dbg_recoveries;

/* test 27: with the RX work in softirq on the interrupt core, the receiving process often shares that core
 * (RX 714-926 Mbit/s, core at 100%); RPS does not help (copy + GRO stay on that core). A NAPI thread is placed
 * by the scheduler away from the consumer: 950-954 Mbit/s (TCP line rate) in every run. */
static bool napi_threaded = true;
module_param(napi_threaded, bool, 0444);

/* rx_split: split RX over two NAPI threads of this driver, one emptying the ring and one feeding the stack, so that
 * both cores are used without RPS (whose second half runs in ksoftirqd, out of the driver's reach). RPS must stay off
 * for these netdevs (platform hook packet-steering.sh), otherwise frames change cores twice. Writable: 0 = one thread;
 * a switch under load may reorder a few frames. */
static int rx_split = 2;
/* 0 = off, 1 = all frames to the second thread (its core saturates at ~60 kpps with torrents: drops), 2 = only frames from
 * DSL/WAN; frames from the LAN stay in the first thread. A direction never changes threads, so flows stay in order. */
module_param(rx_split, int, 0644);
#define FWDQ_LIMIT	4096
static unsigned long long fwd_frames, fwd_drops;
static unsigned int fwd_max;
static int rxsplit_stat_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "frames %llu drops %llu queue_max %u limit %d\n", fwd_frames, fwd_drops, fwd_max, FWDQ_LIMIT);
}
static const struct kernel_param_ops rxsplit_stat_ops = { .get = rxsplit_stat_get };
module_param_cb(rxsplit_stat, &rxsplit_stat_ops, NULL, 0444);

/* GbE WAN: EMAC0 <- crossbar <- single GPHY (PHY 12). Upstream direction of the runner: CPU-TX queue of fast
 * runner B -> WAN channel 0 (RDD_WAN1_CHANNEL_BASE, Ethernet WAN), rate controller 0, queue 0, WAN flow 0.
 * RX: same CPU RX ring 0, source bridge port 1 (BL_LILAC_RDD_WAN1_BRIDGE_PORT) in descriptor word 0 bits 14-18. */
struct rdp_wan {
	struct net_device *ndev;
	struct device_node *np, *phy_np;
	spinlock_t tx_lock;
	int link, speed, duplex;
	void __iomem *sphy;	/* single GPHY control register in the switch's REG block */
};
static struct rdp_wan *rwan;
static unsigned long long wan_qdrops, wan_spins;

/* tx_mode 0: bounce buffer + rdd_cpu_tx_write_eth_packet (two copies); 1: bcm63138_rdd_tx_fill, skb copied
 * straight into the BPM buffer. tx_csum: NETIF_F_SG|NETIF_F_HW_CSUM, checksum computed during that copy
 * (needs tx_mode 1). prof: per-step TX time profile (writing it resets the counters). */
static int tx_mode = 1;
module_param(tx_mode, int, 0644);
static int prof;
/* backpressure: stop the netdev queue while more than tx_qlimit frames wait in the EMAC1 queue 0 of the runner
 * (ingress - egress counter of its ETH TX queue descriptor); 0 = off */
static int tx_qlimit = 64;
/* DIAGNOSTIC flight recorder: the last steps of each core, printed by the surviving core on a panic (a core locked up
 * with interrupts off cannot print its own backtrace on this SoC). */
#define CRUMBS 32
struct rdp_crumb_rec { u64 t; const char *what; unsigned int line; struct task_struct *task; };
static struct rdp_crumb_rec crumbs[NR_CPUS][CRUMBS];
static unsigned int crumb_pos[NR_CPUS];

void rdp_crumb(const char *what, unsigned int line)
{
	unsigned long flags;
	struct rdp_crumb_rec *c;
	int cpu;

	local_irq_save(flags);
	cpu = smp_processor_id();
	c = &crumbs[cpu][crumb_pos[cpu]++ % CRUMBS];
	c->t = local_clock();
	c->what = what;
	c->line = line;
	c->task = current;
	local_irq_restore(flags);
}

static void rdp_crumb_dump(void)
{
	u64 now = local_clock();
	int cpu, i;

	pr_emerg("rdp: int_lock_irq %s, module text %px\n", spin_is_locked(&int_lock_irq) ? "LOCKED" : "free", rdp_crumb);
	for_each_online_cpu(cpu) {
		struct pt_regs *regs = per_cpu(__irq_regs, cpu);
		struct task_struct *t = NULL;
		unsigned int pos = READ_ONCE(crumb_pos[cpu]);

		for (i = CRUMBS; i > 0; i--) {
			struct rdp_crumb_rec *c = &crumbs[cpu][(pos - i) % CRUMBS];

			if (!c->what)
				continue;
			t = c->task;
			pr_emerg("rdp: cpu%d -%lld us %s:%u/%x task %px\n", cpu, div_s64((s64)(now - c->t), 1000), c->what,
				 c->line, c->line, t);
		}
		if (regs && virt_addr_valid(regs))
			pr_emerg("rdp: cpu%d in interrupt, interrupted pc %08lx lr %08lx sp %08lx\n", cpu, regs->ARM_pc,
				 regs->ARM_lr, regs->ARM_sp);
		if (cpu != raw_smp_processor_id() && t) {
			/* kernel text/module addresses on the stack of the task last seen on that core (may include stale ones) */
			unsigned long *w = task_stack_page(t), *end = (void *)w + THREAD_SIZE;

			if ((unsigned long *)regs > w && (unsigned long *)regs < end)
				w = (unsigned long *)regs;
			for (i = 0, w++; w < end && i < 100; w++)
				if (*w >= MODULES_VADDR && *w < PAGE_OFFSET + SZ_16M) {
					pr_emerg("rdp: cpu%d stack %px: %08lx\n", cpu, w, *w);
					i++;
				}
		}
	}
}

static int rdp_panic(struct notifier_block *nb, unsigned long ev, void *p)
{
	rdp_crumb_dump();
	return NOTIFY_DONE;
}
static struct notifier_block rdp_panic_nb = { .notifier_call = rdp_panic, .priority = INT_MAX };

/* DIAGNOSTIC: a 100 ms timer on each core watches the other one. The panic notifier alone is too late (2026-12-26 20:42: the
 * box was reset before the panic). After 2 s of silence dump both recorders, after 5 s show whether the silent core still
 * makes steps (live loop) or none at all (stuck on one instruction or in code without recorder calls). */
static struct hrtimer beat_timer[NR_CPUS];
static u64 beat[NR_CPUS];
static unsigned int beat_state[NR_CPUS], beat_pos[NR_CPUS];

static enum hrtimer_restart beat_fn(struct hrtimer *t)
{
	int cpu = smp_processor_id(), o;
	struct pt_regs *regs = get_irq_regs();
	u64 now = local_clock();

	WRITE_ONCE(beat[cpu], now);
	rdp_crumb("tick, interrupted pc", regs ? regs->ARM_pc : 0);
	for_each_online_cpu(o) {
		s64 silent = now - READ_ONCE(beat[o]);

		if (o == cpu || !READ_ONCE(beat[o]))
			continue;
		if (silent < 1000000000LL) {
			if (beat_state[o])
				pr_emerg("rdp: cpu%d is back\n", o);
			beat_state[o] = 0;
		} else if (silent >= 2000000000LL && !beat_state[o]) {
			beat_state[o] = 1;
			beat_pos[o] = READ_ONCE(crumb_pos[o]);
			pr_emerg("rdp: cpu%d SILENT for %lld ms, seen by cpu%d\n", o, div_s64(silent, 1000000), cpu);
			rdp_crumb_dump();
		} else if (silent >= 5000000000LL && beat_state[o] == 1) {
			beat_state[o] = 2;
			pr_emerg("rdp: cpu%d still silent, %u recorder steps since the first dump, int_lock_irq %s\n", o,
				 READ_ONCE(crumb_pos[o]) - beat_pos[o], spin_is_locked(&int_lock_irq) ? "LOCKED" : "free");
		}
	}
	hrtimer_forward_now(t, ms_to_ktime(100));
	return HRTIMER_RESTART;
}

static void beat_start(void *unused)
{
	struct hrtimer *t = &beat_timer[smp_processor_id()];

	hrtimer_start(t, ms_to_ktime(100), HRTIMER_MODE_REL_PINNED_HARD);
}

/* self test: keep core 0 busy with interrupts off for 2.6 s (the lockup detector needs ~10 s) */
static void beat_test_spin(void *unused)
{
	unsigned long flags;

	local_irq_save(flags);
	rdp_crumb("SELF TEST", 0);
	mdelay(2600);
	local_irq_restore(flags);
}

static int beat_test_set(const char *val, const struct kernel_param *kp)
{
	return smp_call_function_single(0, beat_test_spin, NULL, 1);
}
static const struct kernel_param_ops beat_test_ops = { .set = beat_test_set };
module_param_cb(beat_test, &beat_test_ops, NULL, 0200);

module_param(tx_qlimit, int, 0644);
static u32 txq_off;	/* RDP offset of the EMAC1 queue 0 descriptor */
static unsigned long long tx_stops, tx_occ_max;
static struct hrtimer tx_timer;

/* frames handed to the runner for EMAC1 minus frames EMAC1 has transmitted (UniMAC MIB tx packets).
 * test 19: the ETH TX queue descriptor never shows more than 1 frame, so it is no measure. */
static atomic_t tx_sent;
static u32 mib_base, mib_last, mib_stall, tx_lost;

static u32 mib_tx(void)
{
	return rdp_rd(UMAC_MIB(1) + 0xa8);
}

static u32 txq_occ(void)
{
	s32 o = (u32)atomic_read(&tx_sent) - (mib_tx() - mib_base);

	/* seen at -1 on the box: must not look like a full queue */
	return o > 0 ? o : 0;
}

/* called while stopped: if EMAC1 made no progress for ~3 ms the rest was lost: resync */
static bool txq_stalled(void)
{
	u32 m = mib_tx();

	if (m != mib_last) {
		mib_last = m;
		mib_stall = 0;
		return false;
	}
	if (++mib_stall < 200)
		return false;
	tx_lost += txq_occ();
	mib_base = m - (u32)atomic_read(&tx_sent);
	mib_stall = 0;
	return true;
}

static void txq_find(void)
{
	RDD_ETH_TX_QUEUES_POINTERS_TABLE_DTS *t = (RDD_ETH_TX_QUEUES_POINTERS_TABLE_DTS *)
		(DEVICE_ADDRESS(RUNNER_PRIVATE_0_OFFSET) + ETH_TX_QUEUES_POINTERS_TABLE_ADDRESS);
	uint16_t off;

	RDD_ETH_TX_QUEUE_POINTERS_ENTRY_TX_QUEUE_POINTER_READ(off,
		&t->entry[BL_LILAC_RDD_EMAC_ID_1 * RDD_EMAC_NUMBER_OF_QUEUES + 0]);
	txq_off = RUNNER_PRIVATE_0_OFFSET + off;
	mib_base = mib_last = mib_tx();
	atomic_set(&tx_sent, 0);
	pr_info("rdp: EMAC1 q0 descriptor at RDP+%#x: %08x %08x %08x %08x\n", txq_off, rdp_rd(txq_off),
		rdp_rd(txq_off + 4), rdp_rd(txq_off + 8), rdp_rd(txq_off + 12));
}

static unsigned long long tx_spins, tx_qdrops, tx_csum_done, blast_ns, blast_n, blast_spins;

static int prof_set(const char *val, const struct kernel_param *kp)
{
	memset(&bcm63138_tx_prof, 0, sizeof(bcm63138_tx_prof));
	tx_spins = tx_qdrops = tx_csum_done = tx_stops = tx_occ_max = 0;
	tx_lost = 0;
	return param_set_int(val, kp);
}
static const struct kernel_param_ops prof_ops = { .set = prof_set, .get = param_get_int };
module_param_cb(prof, &prof_ops, &prof, 0644);

unsigned long long bcm63138_ns(void)
{
	return ktime_get_ns();
}

static int txprof_get(char *buf, const struct kernel_param *kp)
{
	struct bcm63138_tx_prof *p = &bcm63138_tx_prof;
	unsigned long long n = p->n ? p->n : 1;

	return sysfs_emit(buf, "mode %d prof %d csum %d n %llu qfull %llu bpmfail %llu spins %llu qdrops %llu csum_done %llu "
			  "avg_ns bpm %llu fill %llu clean %llu desc %llu qlimit %d stops %llu inflight_max %llu inflight %u lost %u ring_drops %u rx_zc %d rx_nomem %llu | blast n %llu ns %llu spins %llu\n",
			  tx_mode, prof, rnet ? !!(rnet->ndev->features & NETIF_F_HW_CSUM) : -1, p->n, p->qfull,
			  p->bpmfail, tx_spins, tx_qdrops, tx_csum_done, div64_u64(p->bpm_ns, n), div64_u64(p->fill_ns, n),
			  div64_u64(p->clean_ns, n), div64_u64(p->desc_ns, n), tx_qlimit, tx_stops, tx_occ_max,
			  txq_off ? txq_occ() : 0, tx_lost, rdp_rd(0x7500 + RX_RING_ID * 16 + 8) & 0xffff, rx_zc, rx_nomem, blast_n, blast_ns, blast_spins);
}
static const struct kernel_param_ops txprof_ops = { .get = txprof_get };
module_param_cb(txprof, &txprof_ops, NULL, 0444);

static int tx_csum_set(const char *val, const struct kernel_param *kp)
{
	bool on;
	int rc = kstrtobool(val, &on);

	if (rc || !rnet)
		return rc ? rc : -ENODEV;
	rtnl_lock();
	if (on)
		rnet->ndev->wanted_features |= NETIF_F_SG | NETIF_F_HW_CSUM;
	else
		rnet->ndev->wanted_features &= ~(NETIF_F_SG | NETIF_F_HW_CSUM);
	netdev_update_features(rnet->ndev);
	rtnl_unlock();
	return 0;
}
static int tx_csum_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "%d\n", rnet ? !!(rnet->ndev->features & NETIF_F_HW_CSUM) : -1);
}
static const struct kernel_param_ops tx_csum_ops = { .set = tx_csum_set, .get = tx_csum_get };
module_param_cb(tx_csum, &tx_csum_ops, NULL, 0644);

struct fill_ctx {
	struct sk_buff *skb;	/* or NULL: copy from buf */
	const u8 *buf;
	unsigned int len, flen;
	bool notag;		/* WAN (EMAC0): never a Broadcom tag */
};

/* skb -> BPM buffer: Broadcom tag after the MACs (tag_port >= 0), checksum during the copy for
 * CHECKSUM_PARTIAL, zero padding to the minimum length */
static void fill_skb(u8 *dst, void *arg)
{
	struct fill_ctx *c = arg;
	struct sk_buff *skb = c->skb;
	unsigned int sh = (tag_port >= 0 && !c->notag) ? 4 : 0;
	int tp = tag_port;

	if (!skb) {
		memcpy(dst, c->buf, c->len);
		return;
	}
	if (sh) {
		skb_copy_bits(skb, 0, dst, 12);
		dst[12] = 0x20;
		dst[13] = 0;
		dst[14] = tp == 8 ? 1 : 0;
		dst[15] = tp == 8 ? 0 : 1 << tp;
	}
	if (skb->ip_summed == CHECKSUM_PARTIAL) {
		unsigned int cs = skb_checksum_start_offset(skb);
		__wsum sum;

		if (sh)
			skb_copy_bits(skb, 12, dst + 16, cs - 12);
		else
			skb_copy_bits(skb, 0, dst, cs);
		sum = skb_copy_and_csum_bits(skb, cs, dst + sh + cs, c->len - cs);
		put_unaligned(csum_fold(sum), (__sum16 *)(dst + sh + cs + skb->csum_offset));
		tx_csum_done++;
	} else if (sh) {
		skb_copy_bits(skb, 12, dst + 16, c->len - 12);
	} else {
		skb_copy_bits(skb, 0, dst, c->len);
	}
	if (c->flen > c->len + sh)
		memset(dst + c->len + sh, 0, c->flen - c->len - sh);
}

/* queue full (8 descriptors): wait up to ~50 us for the runner */
static u32 tx_fill_retry(struct fill_ctx *c, unsigned long long *spins)
{
	u32 rc;
	int i;

	for (i = 0; i < 200; i++) {
		rc = bcm63138_rdd_tx_fill(c->flen, BL_LILAC_RDD_EMAC_ID_1, BL_LILAC_RDD_QUEUE_0, fill_skb, c, prof);
		if (rc == BL_LILAC_RDD_OK)
			atomic_inc(&tx_sent);
		if (rc != BL_LILAC_RDD_ERROR_CPU_TX_QUEUE_FULL)
			return rc;
		(*spins)++;
		ndelay(250);
	}
	return rc;
}

/* blast=N: N 1514-byte frames (+ tag) to the host MAC, ethertype 0x88b5, through the current tx_mode */
static int blast_set(const char *val, const struct kernel_param *kp)
{
	static u8 f[1518];
	/* always with a Broadcom tag (for LAN 2 = SF2 port 1 without tag_port): the IMP expects one */
	unsigned int n, i, sh = 4, bp = tag_port >= 0 ? tag_port : 1;
	struct fill_ctx c = { .buf = f, .len = 1514 + sh, .flen = 1514 + sh };
	u64 t0;
	int rc = kstrtouint(val, 0, &n);

	if (rc || n > 200000)
		return rc ? rc : -EINVAL;
	memcpy(f, "\x10\x66\x6a\xe7\xd3\x50\x02\x63\x13\x80\x00\x01", 12);
	f[12] = 0x20; f[13] = 0; f[14] = 0; f[15] = 1 << bp;
	f[12 + sh] = 0x88;
	f[13 + sh] = 0xb5;
	memset(f + 14 + sh, 0x5a, 1500);
	blast_spins = 0;
	t0 = ktime_get_ns();
	for (i = 0; i < n; i++) {
		u32 r;

		while (tx_qlimit && txq_occ() >= tx_qlimit) {
			udelay(15);
			blast_spins++;
			if (txq_stalled())
				break;
		}
		if (tx_mode == 0) {
			int k;

			for (k = 0; k < 200; k++) {
				r = rdd_cpu_tx_write_eth_packet(f, c.flen, BL_LILAC_RDD_EMAC_ID_1, 0, BL_LILAC_RDD_QUEUE_0);
				if (r == BL_LILAC_RDD_OK)
					atomic_inc(&tx_sent);
				if (r != BL_LILAC_RDD_ERROR_CPU_TX_QUEUE_FULL)
					break;
				blast_spins++;
				ndelay(250);
			}
		} else {
			r = tx_fill_retry(&c, &blast_spins);
		}
		if (r) {
			pr_info("rdp: blast stopped at %u, rc %u\n", i, r);
			break;
		}
		if ((i & 1023) == 1023)
			cond_resched();
	}
	blast_ns = ktime_get_ns() - t0;
	blast_n = i;
	pr_info("rdp: blast mode %d: %u frames in %llu us = %llu Mbit/s on the wire, spins %llu\n", tx_mode, i,
		div64_u64(blast_ns, 1000), blast_ns ? div64_u64((u64)i * 1538 * 8 * 1000, blast_ns) : 0, blast_spins);
	return 0;
}
static void wan_tm_dump(const char *when);
static void sar_dump(const char *when);
static struct net_device *rptm_ndev;
static unsigned long long rx_src[32];
static int dump_set(const char *val, const struct kernel_param *kp)
{
	dump_emac("dump");
	dump_bbh_rx("dump");
	dump_rdd_counters("dump");
	wan_tm_dump("dump");
	sar_dump("dump");
	pr_info("rdp rx by source bridge port: wan0 %llu wan1 %llu lan0 %llu lan1 %llu other %llu\n",
		rx_src[0], rx_src[1], rx_src[2], rx_src[3],
		rx_src[4] + rx_src[5] + rx_src[6] + rx_src[7] + rx_src[8] + rx_src[9] + rx_src[10] + rx_src[11]);
	dump_ring_desc("dump");
	return 0;
}
static const struct kernel_param_ops dump_ops = { .set = dump_set };
module_param_cb(dump, &dump_ops, NULL, 0200);

static const struct kernel_param_ops blast_ops = { .set = blast_set };
module_param_cb(blast, &blast_ops, NULL, 0200);

static inline bool rx_ready(unsigned int head)
{
	return be32_to_cpu(READ_ONCE(rx_ring[head * 4 + 2])) & 0x80000000;
}

static void rx_give_back(unsigned int head)
{
	__be32 *d = &rx_ring[head * 4];

	d[0] = 0;
	d[1] = 0;
	d[3] = 0;
	wmb();
	d[2] = cpu_to_be32(rx_addr(head) & 0x7fffffff);
}

static unsigned long fwd_last;	/* jiffies of the last fwd poll */
/* hand a poll's worth of frames to fwd_napi; a full queue drops here instead of growing without bound */
static void fwd_enqueue(struct rdp_net *rn, struct sk_buff_head *list)
{
	unsigned int n = skb_queue_len(list), qlen;
	unsigned long flags;

	if (!n)
		return;
	spin_lock_irqsave(&rn->fwdq.lock, flags);
	qlen = skb_queue_len(&rn->fwdq);
	if (qlen + n <= FWDQ_LIMIT) {
		skb_queue_splice_tail_init(list, &rn->fwdq);
		qlen += n;
		fwd_frames += n;
	}
	spin_unlock_irqrestore(&rn->fwdq.lock, flags);
	if (qlen > fwd_max)
		fwd_max = qlen;
	if (!skb_queue_empty(list)) {
		fwd_drops += n;
		if (printk_ratelimit())
			pr_warn("rdp: fwd queue full: qlen %u, last poll %u ms ago, napi state %lx, thread state %x cpu %u, eth0 %s ptm0 %s\n",
				qlen, jiffies_to_msecs(jiffies - fwd_last), rn->fwd_napi.state,
				rn->fwd_napi.thread ? READ_ONCE(rn->fwd_napi.thread->__state) : 0,
				rn->fwd_napi.thread ? task_cpu(rn->fwd_napi.thread) : 99,
				netif_queue_stopped(rn->ndev) ? "stopped" : "ok",
				rptm_ndev && netif_queue_stopped(rptm_ndev) ? "stopped" : "ok");
		rn->ndev->stats.rx_dropped += n;
		__skb_queue_purge(list);
	}
	/* sets NAPI_STATE_MISSED if fwd_napi is just completing, so no frame is left behind */
	napi_schedule(&rn->fwd_napi);
}

static int rdp_fwd_poll(struct napi_struct *napi, int budget)
{
	struct rdp_net *rn = container_of(napi, struct rdp_net, fwd_napi);
	int done = 0;

	fwd_last = jiffies;
	rdp_crumb("fwd poll", 0);
	while (done < budget) {
		struct sk_buff *skb = __skb_dequeue(&rn->fwd_work);

		if (!skb) {
			unsigned long flags;

			spin_lock_irqsave(&rn->fwdq.lock, flags);
			skb_queue_splice_tail_init(&rn->fwdq, &rn->fwd_work);
			spin_unlock_irqrestore(&rn->fwdq.lock, flags);
			skb = __skb_dequeue(&rn->fwd_work);
			if (!skb)
				break;
		}
		done++;
		if (netif_running(skb->dev))	/* eth1/ptm0 may have been closed meanwhile */
			napi_gro_receive(napi, skb);
		else
			dev_kfree_skb_any(skb);
	}
	rdp_crumb("fwd poll end", done);
	if (done < budget)
		napi_complete_done(napi, done);
	return done;
}

static int rdp_poll(struct napi_struct *napi, int budget)
{
	struct rdp_net *rn = container_of(napi, struct rdp_net, napi);
	struct net_device *ndev = rn->ndev;
	int split = READ_ONCE(rx_split);
	struct sk_buff_head list;
	int done = 0;

	__skb_queue_head_init(&list);
	dbg_poll_calls++;
	rdp_crumb("rx poll", rn->head);
	while (done < budget && rx_ready(rn->head)) {
		__be32 *d = &rx_ring[rn->head * 4];
		u32 len, w0;
		u8 *buf = rx_zc ? NULL : rx_bufs + rn->head * RX_BUF_SIZE;
		struct sk_buff *skb;

		struct net_device *rxdev = ndev;
		bool strip;
		unsigned int h = rn->head;

		rmb();
		w0 = be32_to_cpu(d[0]);
		len = w0 & 0x3fff;
		rx_src[(w0 >> 14) & 0x1f]++;
		if (((w0 >> 14) & 0x1f) == BL_LILAC_RDD_WAN1_BRIDGE_PORT && rwan)
			rxdev = rwan->ndev;
		else if (((w0 >> 14) & 0x1f) == BL_LILAC_RDD_WAN0_BRIDGE_PORT && rptm_ndev)
			rxdev = rptm_ndev;
		strip = rxdev == ndev && tag_port >= 0;
		if (len > RX_BUF_SIZE)
			len = RX_BUF_SIZE;
		if (rx_zc) {
			void *frag = rx_frag[h];
			dma_addr_t a = rx_dma[h];
			unsigned int off = rx_off[h];
			u64 t0 = 0, t1 = 0, t2 = 0;

			skb = NULL;
			if (rx_prof)
				t0 = bcm63138_ns();
			if (rx_frag_new(h, true)) {
				if (rx_prof)
					t1 = bcm63138_ns();
				/* the runner wrote len bytes: invalidate just those, then drop the mapping */
				dma_sync_single_for_cpu(rdp_dummy_dev, a, len, DMA_FROM_DEVICE);
				dma_unmap_single_attrs(rdp_dummy_dev, a, RX_BUF_SIZE, DMA_FROM_DEVICE,
						       DMA_ATTR_SKIP_CPU_SYNC);
				if (rx_prof)
					t2 = bcm63138_ns();
				skb = napi_build_skb(frag, RX_FRAG_SIZE);
				if (rx_prof) {
					u64 t3 = bcm63138_ns();

					rxp_new += t1 - t0;
					rxp_sync += t2 - t1;
					rxp_build += t3 - t2;
				}
				if (skb) {
					skb_reserve(skb, off);
					skb_put(skb, len);
					if (strip && len >= 18) {
						/* Broadcom tag after the source MAC: move the MACs over it */
						memmove(skb->data + 4, skb->data, 12);
						skb_pull(skb, 4);
					}
				} else {
					skb_free_frag(frag);
				}
			} else {
				rx_nomem++;	/* entry keeps its buffer, frame dropped */
			}
			rx_give_back(h);
		} else {
			u64 t0 = 0, t1 = 0, t2 = 0;

			if (rx_prof)
				t0 = bcm63138_ns();
			rx_sync_cpu(rn->head, len);
			if (rx_prof)
				t1 = bcm63138_ns();
			if (strip && len >= 18) {
				/* Broadcom tag after the source MAC: drop it */
				skb = napi_alloc_skb(napi, len - 4);
				if (skb) {
					skb_put_data(skb, buf, 12);
					skb_put_data(skb, buf + 16, len - 16);
				}
			} else {
				skb = napi_alloc_skb(napi, len);
				if (skb)
					skb_put_data(skb, buf, len);
			}
			if (rx_prof)
				t2 = bcm63138_ns();
			if (rx_devsync)
				rx_sync_dev(rn->head, len);
			rx_give_back(rn->head);
			if (rx_prof) {
				/* copy path: sync = rx_sync_cpu, build = alloc + copy, new = rx_sync_dev */
				rxp_sync += t1 - t0;
				rxp_build += t2 - t1;
				rxp_new += bcm63138_ns() - t2;
			}
		}
		rn->head = (rn->head + 1) % RX_ENTRIES;
		done++;
		if (!skb || !netif_running(rxdev)) {
			if (skb)
				dev_kfree_skb_any(skb);
			rxdev->stats.rx_dropped++;
			continue;
		}
		if (rxdev == rptm_ndev || (rxdev == ndev && !strip))
			fc_rx(skb->data, skb->len, (w0 >> 14) & 0x1f, rxdev == ndev);
		/* the runner hands frames over without FCS (test 14: length = frame w/o CRC) */
		skb->protocol = eth_type_trans(skb, rxdev);
		rxdev->stats.rx_packets++;
		rxdev->stats.rx_bytes += skb->len;
		if (split == 1 || (split && rxdev != ndev)) {
			__skb_queue_tail(&list, skb);
		} else if (rx_prof) {
			u64 t = bcm63138_ns();

			napi_gro_receive(napi, skb);
			rxp_gro += bcm63138_ns() - t;
			rxp_n++;
		} else {
			napi_gro_receive(napi, skb);
		}
	}
	rdp_crumb("rx enqueue", done);
	fwd_enqueue(rn, &list);
	rdp_crumb("rx poll end", done);
	if (done < budget && napi_complete_done(napi, done)) {
		dbg_complete++;
		/* Re-enable the interrupt but DO NOT clear it first. The ISR disabled the runner interrupt
		 * while we drained, so any frame that arrived meanwhile set its status bit with the line held
		 * low. Enabling now, with that status intact, drives the aggregated line high -> the edge-
		 * triggered GIC raises a fresh interrupt for it. The OLD code cleared here *before* enabling,
		 * erasing that status, so no edge was raised and the frame could sit unserviced: that is the
		 * lost interrupt behind the freezes. Mirrors stock bcmeapi_napi_post, which enables w/o clear. */
		rdd_interrupt_unmask(0, 0);
		/* Secondary net = stock's ring-not-empty re-check: if a frame is already visible, re-poll with
		 * the interrupt disabled again (stock's ring-not-empty branch). dma_rmb so the descriptor is
		 * visible to rx_ready. The enable-without-clear above is the primary guarantee; this covers the
		 * window where the runner set status just as we complete, before its edge is delivered. */
		dma_rmb();
		if (rx_ready(rn->head)) {
			dbg_recheck_true++;
			dbg_recheck_sched++;
			rdd_interrupt_mask(0, 0);
			rdd_interrupt_clear(0, 0);
			napi_schedule(napi);
		}
	}
	if (done >= budget)
		dbg_budget_hit++;
	return done;
}

static irqreturn_t rdp_isr(int irq, void *dev_id)
{
	struct rdp_net *rn = dev_id;

	dbg_isr++;
	rdp_crumb("isr", 0);
	/* Standard NAPI: disable the runner interrupt so it will not re-fire while we drain, clear/ack
	 * the current assertion, then schedule the poll. The completion re-enables. Keeping the source
	 * disabled during the drain holds the aggregated line quiet, which is what makes the edge-
	 * triggered GIC reliable (no rapid toggling to lose edges against). */
	rdd_interrupt_mask(0, 0);
	rdd_interrupt_clear(0, 0);
	napi_schedule(&rn->napi);
	return IRQ_HANDLED;
}

static netdev_tx_t rdp_xmit(struct sk_buff *skb, struct net_device *ndev)
{
	struct rdp_net *rn = netdev_priv(ndev);
	unsigned int len = skb->len, flen;
	u32 rc;

	if (len > sizeof(rn->txbuf) - 4 || len < 14) {
		ndev->stats.tx_dropped++;
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}
	if (tx_mode) {
		struct fill_ctx c = { .skb = skb, .len = len };

		c.flen = len + (tag_port >= 0 ? 4 : 0);
		if (c.flen < (tag_port >= 0 ? 64u : 60u))
			c.flen = tag_port >= 0 ? 64 : 60;
		spin_lock(&rn->tx_lock);
		rc = tx_fill_retry(&c, &tx_spins);
		spin_unlock(&rn->tx_lock);
		if (rc == BL_LILAC_RDD_ERROR_CPU_TX_QUEUE_FULL)
			tx_qdrops++;
		goto done;
	}
	if (skb->ip_summed == CHECKSUM_PARTIAL && skb_checksum_help(skb)) {
		ndev->stats.tx_dropped++;
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}
	spin_lock(&rn->tx_lock);
	if (tag_port >= 0) {
		skb_copy_bits(skb, 0, rn->txbuf, 12);
		rn->txbuf[12] = 0x20;	/* opcode 1 */
		rn->txbuf[13] = 0;
		rn->txbuf[14] = tag_port == 8 ? 1 : 0;
		rn->txbuf[15] = tag_port == 8 ? 0 : 1 << tag_port;
		skb_copy_bits(skb, 12, rn->txbuf + 16, len - 12);
		flen = len + 4;
	} else {
		skb_copy_bits(skb, 0, rn->txbuf, len);
		flen = len;
	}
	/* pad to the Ethernet minimum (plus tag) */
	if (flen < (tag_port >= 0 ? 64u : 60u)) {
		unsigned int min = tag_port >= 0 ? 64 : 60;

		memset(rn->txbuf + flen, 0, min - flen);
		flen = min;
	}
	rc = rdd_cpu_tx_write_eth_packet(rn->txbuf, flen, BL_LILAC_RDD_EMAC_ID_1, 0, BL_LILAC_RDD_QUEUE_0);
	if (rc == BL_LILAC_RDD_OK)
		atomic_inc(&tx_sent);
	spin_unlock(&rn->tx_lock);
done:
	if (tx_qlimit) {
		u32 o = txq_occ();

		if (o > tx_occ_max)
			tx_occ_max = o;
		if (o >= tx_qlimit) {
			netif_stop_queue(ndev);
			tx_stops++;
			mib_stall = 0;
			hrtimer_start(&tx_timer, ns_to_ktime(15000), HRTIMER_MODE_REL);
		}
	}
	if (rc) {
		ndev->stats.tx_dropped++;
		net_ratelimited_function(netdev_warn, ndev, "tx rc %u\n", rc);
	} else {
		ndev->stats.tx_packets++;
		ndev->stats.tx_bytes += len;
	}
	dev_kfree_skb_any(skb);
	return NETDEV_TX_OK;
}

static enum hrtimer_restart tx_timer_fn(struct hrtimer *t)
{
	rdp_crumb("tx timer", 0);
	if (rnet && tx_qlimit && txq_occ() >= tx_qlimit / 2 && !txq_stalled()) {
		hrtimer_forward_now(t, ns_to_ktime(15000));
		return HRTIMER_RESTART;
	}
	if (rnet)
		netif_wake_queue(rnet->ndev);
	return HRTIMER_NORESTART;
}

/* CPU RX ring 0 serves eth0 (switch conduit) and eth1 (WAN); its NAPI context lives in eth0's private data.
 * It runs while at least one of the two is up (open/stop run under RTNL, so a plain counter suffices). */
static int rx_users;

/* --- RX-stall observer (read-only diagnosis). Runs at 1 Hz while RX is up. When a frame is ready
 * (CPU owns the head descriptor) but head has not advanced and NAPI is NOT scheduled, we are stalled;
 * dump the runner IRQ mask + pending vector + head descriptor + NAPI state so we can tell a LOST-EDGE
 * (unmasked, not pending, work waiting, unscheduled) from a STUCK-MASKED state. Touches nothing in the
 * datapath - no clear/mask/unmask/schedule. The pr_err lines land in the kernel log, which ramoops
 * preserves across the reach-wdt warm reboot (and the trip-time snapshot's dmesg/logread). --- */
static struct delayed_work dbg_stall_work;
static unsigned int dbg_last_head;
static int dbg_stuck;
static bool dbg_dumped;

static void dbg_stall_check(struct work_struct *w)
{
	unsigned int h = READ_ONCE(rnet->head);
	bool ready = rx_ready(h);
	bool sched = test_bit(NAPI_STATE_SCHED, &rnet->napi.state);

	if (ready && h == dbg_last_head && !sched) {
		if (++dbg_stuck >= 2 && !dbg_dumped) {
			u8 mask = 0xff, vec = 0xff;
			__be32 *d = &rx_ring[h * 4];

			rdd_interrupt_mask_get(0, &mask);
			rdd_interrupt_vector_get(0, &vec);
			pr_err("rdp STALL head=%u ready=1 napi_sched=0 stuck=%d napi.state=0x%lx\n",
			       h, dbg_stuck, rnet->napi.state);
			pr_err("rdp STALL irq0 enable=0x%02x vector=0x%02x (sub0 enabled=%d pending=%d)\n",
			       mask, vec, !!(mask & 1), !!(vec & 1));
			pr_err("rdp STALL desc[%u]=%08x %08x %08x %08x\n", h,
			       be32_to_cpu(d[0]), be32_to_cpu(d[1]), be32_to_cpu(d[2]), be32_to_cpu(d[3]));
			pr_err("rdp STALL cnt poll=%llu complete=%llu recheck_true=%llu recheck_sched=%llu budget_hit=%llu isr=%llu\n",
			       dbg_poll_calls, dbg_complete, dbg_recheck_true, dbg_recheck_sched,
			       dbg_budget_hit, dbg_isr);
			dbg_dumped = true;
			/* INSURANCE: this should NEVER fire if the re-arm fix holds. If it does, recover the
			 * datapath in place (restore the masked->unmasked invariant + kick NAPI) instead of
			 * waiting for reach-wdt's whole-box reboot. The pr_err above makes any firing visible. */
			dbg_recoveries++;
			rdd_interrupt_clear(0, 0);
			rdd_interrupt_unmask(0, 0);
			napi_schedule(&rnet->napi);
			pr_err("rdp STALL: recovery kicked (clear+unmask+napi_schedule); total recoveries=%llu\n",
			       dbg_recoveries);
			dbg_stuck = 0;
		}
	} else {
		dbg_stuck = 0;
		dbg_dumped = false;
	}
	dbg_last_head = h;
	schedule_delayed_work(&dbg_stall_work, msecs_to_jiffies(1000));
}

/* DIAGNOSTIC: 2 ms history of the RX ring, taken by a timer on core 1. Freezes 150 ms after the first sign of
 *  1 = head entry ready, NAPI idle, no progress over 3 samples (lost interrupt), or
 *  2 = head entry empty but the next one filled, no progress over 3 samples (driver and runner out of step),
 * then prints it and, for 1, wakes NAPI WITHOUT touching the interrupt registers. Not a fix: 150 ms are left on purpose
 * so that the history shows whether the runner still raises interrupts while the ring fills. */
#define RXREC 128
#define RXREC_AFTER 75
struct rxrec {
	u64 t;
	unsigned int head, isr, poll, complete;
	u32 ring, drop, sts0, sts1, en0, en1, coal, armed;
	u8 r0, r1, sched;
};
static struct rxrec rxrec[RXREC];
static unsigned int rxrec_pos, rxrec_same, rxrec_left, rxrec_why, rxrec_dumps, rxrec_trig;
static bool rxrec_frozen;
static int rxrec_irq;
static struct hrtimer rxrec_timer;
static struct work_struct rxrec_work;

static enum hrtimer_restart rxrec_fn(struct hrtimer *t)
{
	struct rxrec *r, *prev;
	unsigned int why = 0;

	hrtimer_forward_now(t, ms_to_ktime(2));
	if (READ_ONCE(rxrec_frozen))
		return HRTIMER_RESTART;
	prev = &rxrec[(rxrec_pos - 1) % RXREC];
	r = &rxrec[rxrec_pos % RXREC];
	r->t = local_clock();
	r->head = READ_ONCE(rnet->head);
	r->sched = test_bit(NAPI_STATE_SCHED, &rnet->napi.state);
	r->r0 = rx_ready(r->head);
	r->r1 = rx_ready((r->head + 1) % RX_ENTRIES);
	r->isr = dbg_isr;
	r->poll = dbg_poll_calls;
	r->complete = dbg_complete;
	r->ring = rdp_rd(0x7500 + RX_RING_ID * 16);
	r->drop = rdp_rd(0x7500 + RX_RING_ID * 16 + 8) & 0xffff;
	r->sts0 = rdp_rd(RNR_REGS(0) + 0x8);
	r->sts1 = rdp_rd(RNR_REGS(1) + 0x8);
	r->en0 = rdp_rd(RNR_REGS(0) + 0xc);
	r->en1 = rdp_rd(RNR_REGS(1) + 0xc);
	r->coal = rdp_rd(INTERRUPT_COALESCING_CONFIG_TABLE_ADDRESS + RX_RING_ID * 4);
	r->armed = rdp_rd(INTERRUPT_COALESCING_TIMER_PERIOD_ADDRESS);	/* period << 16 | armed */
	if (rxrec_pos && r->head == prev->head) {
		if (r->r0 && !r->sched)
			why = 1;
		else if (!r->r0 && r->r1)
			why = 2;
	}
	rxrec_same = why ? rxrec_same + 1 : 0;
	if (!rxrec_left && rxrec_same >= 2 && rxrec_dumps < 12) {
		rxrec_why = why;
		rxrec_trig = rxrec_pos;
		rxrec_left = RXREC_AFTER;
	}
	rxrec_pos++;
	if (rxrec_left && !--rxrec_left) {
		WRITE_ONCE(rxrec_frozen, true);
		schedule_work(&rxrec_work);
	}
	return HRTIMER_RESTART;
}

static void rxrec_dump(struct work_struct *w)
{
	unsigned int i, n = 0, h = READ_ONCE(rnet->head);
	bool pend = false, act = false;
	bool idle = rx_ready(h) && !test_bit(NAPI_STATE_SCHED, &rnet->napi.state);

	for (i = 0; i < RX_ENTRIES; i++)
		n += rx_ready(i);
	irq_get_irqchip_state(rxrec_irq, IRQCHIP_STATE_PENDING, &pend);
	irq_get_irqchip_state(rxrec_irq, IRQCHIP_STATE_ACTIVE, &act);
	if (rxrec_why == 1 && idle) {
		local_bh_disable();
		napi_schedule(&rnet->napi);
		local_bh_enable();
	}
	pr_err("rdp RXREC why=%u (1 no irq, 2 out of step, 3 test) head=%u filled=%u gic pending=%d active=%d woken=%d\n",
	       rxrec_why, h, n, pend, act, rxrec_why == 1 && idle);
	for (i = rxrec_pos > RXREC ? rxrec_pos - RXREC : 0; i != rxrec_pos; i++) {
		struct rxrec *r = &rxrec[i % RXREC];
		int d = i - rxrec_trig;

		if (d < -12 || (d > 35 && d % 5))
			continue;
		pr_err("rdp RXREC %d t=%llu h=%u w=%u rdy=%u%u s=%u isr=%u p=%u c=%u drop=%u sts=%08x/%08x en=%08x/%08x co=%08x ar=%08x\n",
		       d, div_u64(r->t, 1000), r->head, (r->ring >> 16) & 0x7ff, r->r0, r->r1, r->sched, r->isr, r->poll,
		       r->complete, r->drop, r->sts0, r->sts1, r->en0, r->en1, r->coal, r->armed);
	}
	rxrec_dumps++;
	rxrec_same = 0;
	rxrec_pos = 0;
	smp_wmb();
	WRITE_ONCE(rxrec_frozen, false);
}

static void rxrec_start(void *unused)
{
	hrtimer_start(&rxrec_timer, ms_to_ktime(2), HRTIMER_MODE_REL_PINNED_HARD);
}

static int rxrec_test_set(const char *val, const struct kernel_param *kp)
{
	if (!rnet || !rx_users || rxrec_left || rxrec_frozen)
		return -EBUSY;
	rxrec_why = 3;
	rxrec_trig = rxrec_pos;
	WRITE_ONCE(rxrec_left, RXREC_AFTER);
	return 0;
}
static const struct kernel_param_ops rxrec_test_ops = { .set = rxrec_test_set };
module_param_cb(rxrec_test, &rxrec_test_ops, NULL, 0200);

static void rx_start(void)
{
	if (rx_users++)
		return;
	napi_enable(&rnet->fwd_napi);
	napi_enable(&rnet->napi);
	rdd_interrupt_clear(0, 0);
	rdd_interrupt_unmask(0, 0);
	if (rx_ready(rnet->head))
		napi_schedule(&rnet->napi);
	dbg_stuck = 0;
	dbg_dumped = false;
	dbg_last_head = rnet->head;
	schedule_delayed_work(&dbg_stall_work, msecs_to_jiffies(1000));
	smp_call_function_single(num_online_cpus() - 1, rxrec_start, NULL, 1);
}

static void rx_stop(void)
{
	if (--rx_users)
		return;
	hrtimer_cancel(&rxrec_timer);
	cancel_work_sync(&rxrec_work);
	rxrec_left = 0;
	rxrec_frozen = false;
	cancel_delayed_work_sync(&dbg_stall_work);
	rdd_interrupt_mask(0, 0);
	napi_disable(&rnet->napi);
	napi_disable(&rnet->fwd_napi);
	skb_queue_purge(&rnet->fwdq);
	__skb_queue_purge(&rnet->fwd_work);
}

static int rdp_open(struct net_device *ndev)
{
	rx_start();
	netif_start_queue(ndev);
	return 0;
}

static int rdp_stop(struct net_device *ndev)
{
	netif_stop_queue(ndev);
	rx_stop();
	return 0;
}

static const struct net_device_ops rdp_netdev_ops = {
	.ndo_open		= rdp_open,
	.ndo_stop		= rdp_stop,
	.ndo_start_xmit		= rdp_xmit,
	.ndo_set_mac_address	= eth_mac_addr,
	.ndo_validate_addr	= eth_validate_addr,
};

/* One core each: left to the scheduler both threads sometimes share a core (slightly lower throughput and higher latency
 * peaks with a busy CPU). OpenWrt's packet_steering would reset this; the target's platform hook keeps it off. */
static void rx_thread_setup(struct task_struct *t, unsigned int cpu)
{
	if (!t)
		return;
	set_user_nice(t, MIN_NICE);
	if (rx_split && cpu_online(cpu))
		set_cpus_allowed_ptr(t, cpumask_of(cpu));
}

static int rdp_net_create(struct platform_device *pdev, int irq)
{
	struct net_device *ndev;
	struct rdp_net *rn;
	int rc;

	ndev = alloc_etherdev(sizeof(*rn));
	if (!ndev)
		return -ENOMEM;
	rn = netdev_priv(ndev);
	rn->ndev = ndev;
	rn->irq = irq;
	spin_lock_init(&rn->tx_lock);
	SET_NETDEV_DEV(ndev, &pdev->dev);
	strscpy(ndev->name, "eth%d", IFNAMSIZ);
	ndev->netdev_ops = &rdp_netdev_ops;
	/* DSA conduit for the SF2 (switch node: ethernet = <&runner>): DT node on the netdev, room for the
	 * 4-byte Broadcom tag (BPM buffers hold 1536 bytes). Checksum during the TX copy for the conduit
	 * and, via vlan_features, the DSA user ports (both TX paths handle CHECKSUM_PARTIAL). */
	ndev->dev.of_node = pdev->dev.of_node;
	ndev->max_mtu = 1508;
	ndev->hw_features = NETIF_F_SG | NETIF_F_HW_CSUM;
	ndev->features = ndev->hw_features;
	ndev->vlan_features = NETIF_F_SG | NETIF_F_HW_CSUM;
	if (of_get_ethdev_address(pdev->dev.of_node, ndev))
		eth_hw_addr_random(ndev);
	skb_queue_head_init(&rn->fwdq);
	__skb_queue_head_init(&rn->fwd_work);
	netif_napi_add(ndev, &rn->napi, rdp_poll);
	netif_napi_add(ndev, &rn->fwd_napi, rdp_fwd_poll);
	txq_find();
	hrtimer_setup(&tx_timer, tx_timer_fn, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	rdd_interrupt_mask(0, 0);
	rc = request_irq(irq, rdp_isr, 0, "bcm63138-runner rx0", rn);
	if (rc) {
		free_netdev(ndev);
		return rc;
	}
	rc = register_netdev(ndev);
	if (rc) {
		free_irq(irq, rn);
		free_netdev(ndev);
		return rc;
	}
	rnet = rn;
	INIT_DELAYED_WORK(&dbg_stall_work, dbg_stall_check);
	INIT_WORK(&rxrec_work, rxrec_dump);
	hrtimer_setup(&rxrec_timer, rxrec_fn, CLOCK_MONOTONIC, HRTIMER_MODE_REL_PINNED_HARD);
	rxrec_irq = irq;
	if (napi_threaded && dev_set_threaded(ndev, NETDEV_NAPI_THREADED_ENABLED))
		netdev_warn(ndev, "threaded NAPI not available\n");
	/* All forwarded frames pass these threads. At normal priority any busy process slows it until the RX ring
	 * overflows (4 CPU hogs: 330 instead of 460 Mbit/s, thousands of ring drops). FRITZ!OS runs its RX threads
	 * as SCHED_RR 5; nice -20 gives the same throughput without the risk of starving the rest of the system. */
	rx_thread_setup(rn->napi.thread, 0);
	rx_thread_setup(rn->fwd_napi.thread, 1);
	netdev_info(ndev, "runner netdev, irq %d, mac %pM, tag_port %d, threaded NAPI %d\n", irq, ndev->dev_addr,
		    tag_port, napi_threaded);
	return 0;
}

/* ---- GbE WAN ---- */
static u32 emac0_mib(unsigned int off)
{
	return rdp_rd(0xda000 + 0 * 0x400 + off);
}

static void wan_adjust_link(struct net_device *ndev)
{
	struct rdp_wan *w = netdev_priv(ndev);
	struct phy_device *phy = ndev->phydev;

	if (phy->link == w->link && phy->speed == w->speed && phy->duplex == w->duplex)
		return;
	w->link = phy->link;
	w->speed = phy->speed;
	w->duplex = phy->duplex;
	if (phy->link) {
		mac_hwapi_set_rxtx_enable(rdpa_emac0, 0, 0);
		mac_hwapi_set_speed(rdpa_emac0, phy->speed == SPEED_1000 ? rdpa_emac_rate_1g :
				    phy->speed == SPEED_100 ? rdpa_emac_rate_100m : rdpa_emac_rate_10m);
		mac_hwapi_set_duplex(rdpa_emac0, phy->duplex == DUPLEX_FULL);
		mac_hwapi_set_rxtx_enable(rdpa_emac0, 1, 1);
	} else {
		mac_hwapi_set_rxtx_enable(rdpa_emac0, 0, 0);
	}
	phy_print_status(phy);
}

/* Single GPHY (PHY 12) power: SWITCH_REG + 0x2c (63138_map_part.h sphy_ctrl), same bits as bcm_sf2's
 * REG_SPHY_CNTRL (IDDQ_BIAS 0, EXT_PWR_DOWN 1, IDDQ_GLOBAL_PWR 3, CK25_DIS 4, PHY_RESET 5, PHYAD 12:8).
 * bcm_sf2 leaves it alone on the 63138; power up = reset pulse with all power-down bits clear, as
 * bcm_sf2_gphy_enable_set(true); power down = its (false) sequence. */
#define SPHY_IDDQ_BIAS		BIT(0)
#define SPHY_EXT_PWR_DOWN	BIT(1)
#define SPHY_IDDQ_GLOBAL_PWR	BIT(3)
#define SPHY_CK25_DIS		BIT(4)
#define SPHY_PHY_RESET		BIT(5)

static void wan_phy_power(struct rdp_wan *w, bool on)
{
	u32 r;

	if (!w->sphy)
		return;
	r = readl(w->sphy);
	if (on) {
		r |= SPHY_PHY_RESET;
		r &= ~(SPHY_EXT_PWR_DOWN | SPHY_IDDQ_BIAS | SPHY_IDDQ_GLOBAL_PWR | SPHY_CK25_DIS);
		writel(r, w->sphy);
		udelay(21);
		r &= ~SPHY_PHY_RESET;
	} else {
		r |= SPHY_EXT_PWR_DOWN | SPHY_IDDQ_BIAS | SPHY_PHY_RESET;
		writel(r, w->sphy);
		mdelay(1);
		r |= SPHY_CK25_DIS;
	}
	writel(r, w->sphy);
	netdev_info(w->ndev, "PHY power %s, sphy_ctrl %#x\n", on ? "on" : "off", readl(w->sphy));
}

static int wan_open(struct net_device *ndev)
{
	struct rdp_wan *w = netdev_priv(ndev);
	struct phy_device *phy;

	w->link = w->speed = w->duplex = -1;
	wan_phy_power(w, true);
	phy = of_phy_connect(ndev, w->phy_np, wan_adjust_link, 0, PHY_INTERFACE_MODE_INTERNAL);
	if (!phy) {
		wan_phy_power(w, false);
		return -ENODEV;
	}
	rx_start();
	phy_start(phy);
	netif_start_queue(ndev);
	return 0;
}

static int wan_stop(struct net_device *ndev)
{
	struct rdp_wan *w = netdev_priv(ndev);

	netif_stop_queue(ndev);
	if (ndev->phydev) {
		phy_stop(ndev->phydev);
		phy_disconnect(ndev->phydev);
	}
	mac_hwapi_set_rxtx_enable(rdpa_emac0, 0, 0);
	rx_stop();
	wan_phy_power(w, false);
	return 0;
}

static netdev_tx_t wan_xmit(struct sk_buff *skb, struct net_device *ndev)
{
	struct rdp_wan *w = netdev_priv(ndev);
	struct fill_ctx c = { .skb = skb, .len = skb->len, .notag = true };
	u32 rc = 0;
	int i;

	if (skb->len > 1518 || skb->len < 14) {
		ndev->stats.tx_dropped++;
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}
	c.flen = max(skb->len, 60u);
	spin_lock(&w->tx_lock);
	for (i = 0; i < 200; i++) {
		rc = bcm63138_rdd_tx_fill_us(c.flen, 0, 0, 0, 0, fill_skb, &c);
		if (rc != BL_LILAC_RDD_ERROR_CPU_TX_QUEUE_FULL)
			break;
		wan_spins++;
		ndelay(250);
	}
	spin_unlock(&w->tx_lock);
	if (rc) {
		if (rc == BL_LILAC_RDD_ERROR_CPU_TX_QUEUE_FULL)
			wan_qdrops++;
		ndev->stats.tx_dropped++;
		net_ratelimited_function(netdev_warn, ndev, "tx rc %u\n", rc);
	} else {
		ndev->stats.tx_packets++;
		ndev->stats.tx_bytes += skb->len;
	}
	dev_kfree_skb_any(skb);
	return NETDEV_TX_OK;
}

static const struct net_device_ops wan_netdev_ops = {
	.ndo_open		= wan_open,
	.ndo_stop		= wan_stop,
	.ndo_start_xmit		= wan_xmit,
	.ndo_set_mac_address	= eth_mac_addr,
	.ndo_validate_addr	= eth_validate_addr,
};

/* WAN TX scheduling: channel 0 (Ethernet WAN) in priority mode (already set by the system init), rate
 * controller 0, queue 0 with the LAN queues' packet threshold, no WRED profile, WAN flow 0 -> channel 0 */
static RDD_RATE_CONTROLLER_PARAMS wan_rc = { .sustain_budget = 0, .peak_budget = { 125000000, 0x4000 }, .peak_weight = 0 };

static void wan_tm_dump(const char *when)
{
	RDD_WAN_TX_POINTERS_ENTRY_DTS *e = &wan_tx_pointers_table_ptr->entry[0][0][0];

	pr_info("rdp wan %s: tx queue ptr %#x rc ptr %#x, emac0 rx pkt %u tx pkt %u, qdrops %llu spins %llu qfull %llu\n",
		when, e->wan_tx_queue_ptr, e->rate_controller_ptr, emac0_mib(0x28), emac0_mib(0xa8),
		wan_qdrops, wan_spins, bcm63138_tx_prof.qfull);
}

static int wan_tm_init(void)
{
	u32 rc;

	rc = rdd_wan_channel_set(0, RDD_WAN_CHANNEL_SCHEDULE_PRIORITY, 0);
	pr_info("rdp wan: channel 0 rc %u\n", rc);
	rc = rdd_rate_controller_config(0, BL_LILAC_RDD_RATE_CONTROLLER_0, &wan_rc);
	pr_info("rdp wan: rate controller 0 rc %u\n", rc);
	if (rc)
		return -EIO;
	rc = rdd_wan_tx_queue_config(0, BL_LILAC_RDD_RATE_CONTROLLER_0, BL_LILAC_RDD_QUEUE_0, 0x400,
				     rdd_queue_profile_disabled, 0);
	pr_info("rdp wan: tx queue 0 rc %u\n", rc);
	if (rc)
		return -EIO;
	wan_tm_dump("tm init");
	return 0;
}

static int wan_create(struct platform_device *pdev)
{
	struct device_node *np = of_get_child_by_name(pdev->dev.of_node, "wan");
	struct net_device *ndev;
	struct rdp_wan *w;
	int rc;

	if (!np)
		return 0;
	if (!of_device_is_available(np)) {
		of_node_put(np);
		return 0;
	}
	rc = wan_tm_init();
	if (rc)
		return rc;
	ndev = alloc_etherdev(sizeof(*w));
	if (!ndev)
		return -ENOMEM;
	w = netdev_priv(ndev);
	w->ndev = ndev;
	w->np = np;
	w->phy_np = of_parse_phandle(np, "phy-handle", 0);
	spin_lock_init(&w->tx_lock);
	/* brcm,sphy-ctrl = <&switch offset>: plain ioremap of that one register, the switch driver owns
	 * (and has requested) the block */
	{
		struct of_phandle_args a;
		struct resource res;
		int i;

		if (!of_parse_phandle_with_fixed_args(np, "brcm,sphy-ctrl", 1, 0, &a)) {
			i = of_property_match_string(a.np, "reg-names", "reg");
			if (i >= 0 && !of_address_to_resource(a.np, i, &res))
				w->sphy = devm_ioremap(&pdev->dev, res.start + a.args[0], 4);
			of_node_put(a.np);
		}
		if (!w->sphy)
			dev_warn(&pdev->dev, "wan: no brcm,sphy-ctrl, PHY power left as the bootloader set it\n");
	}
	SET_NETDEV_DEV(ndev, &pdev->dev);
	strscpy(ndev->name, "eth%d", IFNAMSIZ);
	ndev->netdev_ops = &wan_netdev_ops;
	ndev->dev.of_node = np;
	ndev->hw_features = NETIF_F_SG | NETIF_F_HW_CSUM;
	ndev->features = ndev->hw_features;
	if (of_get_ethdev_address(np, ndev))
		eth_hw_addr_random(ndev);
	rc = register_netdev(ndev);
	if (rc) {
		free_netdev(ndev);
		return rc;
	}
	rwan = w;
	netdev_info(ndev, "runner GbE WAN (EMAC0), phy %pOF, mac %pM\n", w->phy_np, ndev->dev_addr);
	/* PHY 12 stays off until eth1 is opened (EVA leaves it on) */
	wan_phy_power(w, false);
	return 0;
}

/* ===================================================================================================
 * DSL WAN (PTM): SAR + runner WAN0 (DSL)
 *
 * Data path as in FRITZ!OS (Broadcom xtmrt impl5 runner mode + bcmxtmcfg, decompiled in
 * re/decomp/bcmxtmcfg-ns): one PTM connection, one TX queue.
 *  - upstream: CPU TX (fast runner B) -> US WAN flow 15 (= MAX_CIRCUIT_TYPES * queue 0 + XCT_PTM, fstat
 *    0xf3 = XCT_PTM << 4 | FSTAT_PTM_ENET_FCS | FSTAT_PTM_CRC) -> WAN channel 1 (= xtmchannel 0 + 1,
 *    RDD_WAN0_CHANNEL_BASE) -> DSL BBH channel 0 -> SAR TX queue 0 -> port 0.
 *  - downstream: SAR port 0 -> DSL BBH -> runner -> CPU RX ring 0, source bridge port 0
 *    (BL_LILAC_RDD_WAN0_BRIDGE_PORT).
 *  - SAR: powered over PMB (pmc_sar_power_up), XTM_PROCESSOR::Initialize at create, link up/down from the
 *    DSL driver (bcm63138_runner_dsl_link) like XTM_PROCESSOR::SetInterfaceLinkInfo + ReconfigureSAR +
 *    XTM_INTERFACE::SetLinkInfo + XTM_CONNECTION::SetLinkInfo (vcid 0, TX queue 0, MP group 0).
 * =================================================================================================== */
#define SAR_PMB_ADDR		(6 | 1 << PMB_BUS_ID_SHIFT)	/* GPL pmc_drv.h 63138: PMB_ADDR_SAR, bus 1 */
#define BPCM_CAPABILITIES	0x04
#define BPCM_SR_CONTROL		0x28
#define BPCM_ZONE0		0x40
#define  ZONE_DPG_CTL_EN	BIT(8)
#define  ZONE_PWR_DN_REQ	BIT(9)
#define  ZONE_PWR_UP_REQ	BIT(10)
#define  ZONE_MEM_PWR_CTL_EN	BIT(11)
#define  ZONE_BLK_RESET_ASSERT	BIT(12)
#define  ZONE_PWR_ON_STATE	BIT(26)

#define PTM_WAN_FLOW		15	/* MAX_CIRCUIT_TYPES (16) * queue 0 + XCT_PTM (15) */
#define PTM_FSTAT		0xf3	/* XCT_PTM << FSTAT_CT_SHIFT | FSTAT_PTM_ENET_FCS | FSTAT_PTM_CRC */
#define PTM_WAN_CHANNEL		1	/* xtmchannel 0 + 1 */

struct rdp_ptm {
	struct net_device *ndev;
	void __iomem *sar, *pmb;
	spinlock_t tx_lock;
	struct work_struct work;
	bool want_up, up;
	u32 us_kbps, ds_kbps;
	int modulation;		/* 8 = G.fast (bcmxtmcfg: MIB modulation, this + 0x6c == 8) */
};
static struct rdp_ptm *rptm;
static int sar_trace = 1;
module_param(sar_trace, int, 0644);
static unsigned long long ptm_qdrops, ptm_spins;
/* test 39: backpressure towards the DSL upstream queue (WAN channel 1, RC 0, queue 0), as tx_qlimit for EMAC1.
 * Test 38 (4 TCP streams up at 160 Mbit/s line rate): the CPU fed the queue faster than the line drains it, then
 * the whole runner data path went dead while the kernel kept running (watchdog never fired). The queue holds
 * BPM buffers (threshold 0x400 frames), so a full queue can starve the BPM pool used by all RX and TX. */
static int ptm_qlimit = 64;
module_param(ptm_qlimit, int, 0644);
static unsigned long long ptm_stops, ptm_stalls, ptm_bpmfail;
static u32 ptm_occ_max, ptm_occ_last, ptm_still;
static struct hrtimer ptm_timer;

static u32 ptm_occ(void)
{
	u32 o = 0;

	rdd_wan_tx_queue_get_occupancy(PTM_WAN_CHANNEL, BL_LILAC_RDD_RATE_CONTROLLER_0, BL_LILAC_RDD_QUEUE_0, &o);
	return o;
}

/* polls every 100 us (one 1500-byte frame at 120 Mbit/s) while the queue is stopped; wakes it below half the
 * limit, or after 50 ms without progress (then logged: the SAR or the line is not draining the queue) */
static enum hrtimer_restart ptm_timer_fn(struct hrtimer *t)
{
	u32 o = ptm_occ();

	rdp_crumb("ptm timer", o);

	if (o != ptm_occ_last) {
		ptm_occ_last = o;
		ptm_still = 0;
	} else if (++ptm_still == 500) {
		ptm_stalls++;
		pr_warn_ratelimited("ptm: upstream queue stuck at %u frames for 50 ms\n", o);
	}
	if (ptm_qlimit && o >= ptm_qlimit / 2 && ptm_still < 500 && !READ_ONCE(fc_count)) {
		hrtimer_forward_now(t, ns_to_ktime(100000));
		return HRTIMER_RESTART;
	}
	if (rptm_ndev)
		netif_wake_queue(rptm_ndev);
	return HRTIMER_NORESTART;
}

/* BPM buffer allocation counters (rdp_bpm.h BPM_GL_BAC 0x78, BPM_UG0-7_BAC 0x58-0x74), read-only */
static u32 bpm_rd(u32 addr)
{
	u32 v;

	READ_32(addr, v);
	return v;
}

static int ptmstat_get(char *buf, const struct kernel_param *kp)
{
	u32 a = BPM_MODULE_REGS_BPM_UG0_BAC_ADDRESS;
	/* user group thresholds (BPM_UG0-7_TRSH 0x30-0x4c) and exclusive thresholds (0x10c-0x128) */
#define T(i) bpm_rd(BPM_MODULE_REGS_ADDRESS + BPM_MODULE_REGS_BPM_UG0_TRSH_OFFSET + 4 * (i))
#define X(i) bpm_rd(BPM_MODULE_REGS_ADDRESS + BPM_MODULE_REGS_BPM_UG0_EXCL_TRSH_OFFSET + 4 * (i))

	return sysfs_emit(buf, "occ %u occ_max %u qlimit %d stops %llu stalls %llu qdrops %llu spins %llu bpmfail %llu "
			  "bpm gl_bac %u gl_trsh %08x ug_bac %u %u %u %u %u %u %u %u ug_status %08x ug_trsh %x %x %x %x %x %x %x %x "
			  "ug_excl %x %x %x %x %x %x %x %x ug_map %08x %08x\n",
			  rptm ? ptm_occ() : 0, ptm_occ_max, ptm_qlimit, ptm_stops, ptm_stalls, ptm_qdrops, ptm_spins,
			  ptm_bpmfail, bpm_rd(BPM_MODULE_REGS_BPM_GL_BAC_ADDRESS), bpm_rd(BPM_MODULE_REGS_BPM_GL_TRSH_ADDRESS),
			  bpm_rd(a), bpm_rd(a + 4), bpm_rd(a + 8), bpm_rd(a + 12), bpm_rd(a + 16), bpm_rd(a + 20),
			  bpm_rd(a + 24), bpm_rd(a + 28), bpm_rd(BPM_MODULE_REGS_ADDRESS + BPM_MODULE_REGS_BPM_UG_STATUS_OFFSET),
			  T(0), T(1), T(2), T(3), T(4), T(5), T(6), T(7), X(0), X(1), X(2), X(3), X(4), X(5), X(6), X(7),
			  bpm_rd(BPM_MODULE_REGS_ADDRESS + BPM_MODULE_REGS_BPM_UG_MAP_R0_OFFSET),
			  bpm_rd(BPM_MODULE_REGS_ADDRESS + BPM_MODULE_REGS_BPM_UG_MAP_R1_OFFSET));
#undef T
#undef X
}
static const struct kernel_param_ops ptmstat_ops = { .get = ptmstat_get };
module_param_cb(ptmstat, &ptmstat_ops, NULL, 0444);
static bool sar_ready, sar_powered;

static u32 sar_rd(u32 o)
{
	return readl(rptm->sar + o);
}

static void sar_wr(u32 o, u32 v)
{
	if (sar_trace)
		pr_info("sar wr %04x = %08x (was %08x)\n", o, v, readl(rptm->sar + o));
	writel(v, rptm->sar + o);
}

static void sar_rmw(u32 o, u32 clear, u32 set)
{
	sar_wr(o, (sar_rd(o) & ~clear) | set);
}

/* GPL pmc_sar_power_up: PowerOnDevice(PMB_ADDR_SAR) + pmc_sar_soft_reset (sr 1 -> 0, gp all) */
static int sar_power_up(void)
{
	u32 cap, v;
	int i, ret;

	ret = bpcm_rd(rptm->pmb, SAR_PMB_ADDR, BPCM_CAPABILITIES, &cap);
	pr_info("sar: pmb cap %08x rc %d\n", cap, ret);
	if (ret)
		return ret;
	for (i = 0; i < (cap & 0xff); i++) {
		u32 off = BPCM_ZONE0 + i * 0x10;

		ret = bpcm_rd(rptm->pmb, SAR_PMB_ADDR, off, &v);
		if (ret)
			return ret;
		pr_info("sar: zone %d ctrl %08x\n", i, v);
		if (v & ZONE_PWR_ON_STATE)
			continue;
		v &= ~ZONE_PWR_DN_REQ;
		v |= ZONE_DPG_CTL_EN | ZONE_PWR_UP_REQ | ZONE_MEM_PWR_CTL_EN | ZONE_BLK_RESET_ASSERT;
		ret = bpcm_wr(rptm->pmb, SAR_PMB_ADDR, off, v);
		if (ret)
			return ret;
		usleep_range(100, 200);
		bpcm_rd(rptm->pmb, SAR_PMB_ADDR, off, &v);
		pr_info("sar: zone %d after power on %08x\n", i, v);
		if (!(v & ZONE_PWR_ON_STATE))
			return -ETIMEDOUT;
	}
	/* BPCM_SR_CONTROL: sr[7:0], gp[31:8] */
	ret = bpcm_wr(rptm->pmb, SAR_PMB_ADDR, BPCM_SR_CONTROL, 0xffffff01);
	if (!ret)
		ret = bpcm_wr(rptm->pmb, SAR_PMB_ADDR, BPCM_SR_CONTROL, 0xffffff00);
	bpcm_rd(rptm->pmb, SAR_PMB_ADDR, BPCM_SR_CONTROL, &v);
	pr_info("sar: soft reset done, sr %08x rc %d\n", v, ret);
	sar_powered = !ret;
	return ret;
}

static void sar_dump(const char *when)
{
	static const u16 r[][2] = {
		{ 0x000, 0x040 }, { 0x050, 0x0b0 }, { 0x140, 0x1c0 }, { 0x200, 0x260 }, { 0x300, 0x360 },
		{ 0x500, 0x520 }, { 0x580, 0x5c0 }, { 0x800, 0x820 }, { 0x900, 0x970 },
		{ 0x1000, 0x1120 }, { 0x1400, 0x1470 },
	};
	int i;
	u32 o;

	if (!rptm || !rptm->sar || !sar_powered)
		return;
	for (i = 0; i < ARRAY_SIZE(r); i++)
		for (o = r[i][0]; o < r[i][1]; o += 16)
			pr_info("sar %s: %08x: %08x %08x %08x %08x\n", when, 0x80004000 + o, sar_rd(o),
				sar_rd(o + 4), sar_rd(o + 8), sar_rd(o + 12));
}

/* XTM_INTERFACE::Initialize(port, 1, 4, 0) */
static void sar_intf_init(int port)
{
	sar_rmw(0x060, 0, BIT(port + 4));
	sar_rmw(0x090, 0, BIT(port + 4));
	sar_rmw(0x080 + port * 4, 0, 0x1fe);
	sar_rmw(0x080 + port * 4, 0x8, 0);
	sar_rmw(0x09c, 0, BIT(8 + port));
	sar_rmw(0x81c, 0, 0x11 << port);
}

/* XTM_PROCESSOR::Initialize (non-bonded) */
static void sar_init(void)
{
	static const u32 hdr[4][4] = {	/* header templates (len, words) as stock, unused by PTM */
		{ 10, 0xaaaa0300, 0x80c20007, 0 }, { 8, 0xaaaa0300, 0x800, 0 }, { 4, 0xfefe03cf, 0, 0 }, { 2, 0, 0, 0 },
	};
	u32 o;
	int i, j;

	pr_info("sar: chip rev %02x, rx ctrl %08x\n", 0, sar_rd(0x090));
	sar_wr(0x814, 0x400640);
	sar_rmw(0x800, 0x007f0000, 0x40000);
	sar_rmw(0x060, 0, 0x803e00);
	sar_rmw(0x090, 0, 0x400);
	sar_wr(0x80c, 0xffffffff);
	sar_wr(0x330, 0xffffffff);
	sar_wr(0x334, 0xffffffff);
	sar_wr(0x09c, 0x200000);
	sar_wr(0x07c, 0);
	sar_wr(0x064, 0);
	sar_wr(0x0a4, 0xffff);
	for (o = 0x100; o <= 0x1bc; o += 4)
		writel(0, rptm->sar + o);
	for (i = 0; i < 4; i++) {
		sar_wr(0x500 + i * 4, hdr[i][0] & 0x1f);
		for (j = 0; j < (hdr[i][0] + 3) / 4; j++)
			sar_wr(0x580 + i * 16 + j * 4, hdr[i][1 + j]);
	}
	sar_wr(0x67c, 1);
	for (o = 0x600; o < 0x6c0; o += 4)	/* clear-on-read MIB counters */
		sar_rd(o);
	sar_wr(0x354, 0);
	sar_wr(0x350, 0);
	sar_wr(0x054, 0xffffffff);
	sar_wr(0x050, 0xffffffff);
	for (i = 0; i < 4; i++)
		sar_intf_init(i);
}

static void sar_wait_paf_idle(void)
{
	int i;

	for (i = 0; i < 50 && (sar_rd(0x804) & 0x3000); i++)
		msleep(100);
}

/* link up/down of port 0, PTM (traffic type 2) */
static void sar_link(bool up, bool gfast)
{
	if (up) {
		/* ReconfigureSAR(0, TRAFFIC_TYPE_PTM): normal (non-bonded) mode */
		sar_wr(0x960, 0x4440444);
		sar_wr(0x810, 0x40ffff);
		sar_rmw(0x060, 0x106, 0);
		sar_rmw(0x090, 0x106, 0);
		sar_rmw(0x078, 0x400000, 0);
		sar_wr(0x968, 0x4440444);
		sar_wr(0x934, 0x5050505);
		sar_wr(0x938, 0x5050505);
		sar_wr(0x330, 0xffffffff);
		sar_wr(0x334, 0xffffffff);
		sar_wr(0x93c, 0xf);
		sar_rmw(0x828, 0x00ffff00, 0);
		if (gfast) {
			sar_rmw(0x800, 0x9, 0);
			sar_rmw(0x060, 0x800, 0);
		} else {
			sar_rmw(0x800, 0, 0x9);
			sar_rmw(0x060, 0, 0x800);
		}
		/* SetInterfaceLinkInfo, link up: 0x7c = max(0x20, 200 MHz / rate / 4) is 0x20 for any rate here */
		sar_rmw(0x064, 0, 0x7000780);
		sar_wr(0x22c, 0x3200);
		sar_wr(0x228, 400);
		sar_rmw(0x090, 0, 1);
		sar_rmw(0x060, 0x40000, 0x1001);
		sar_wr(0x07c, 0x20);
		/* XTM_INTERFACE::SetLinkInfo(port 0 up), interface initialized with param 1: rx bit 4 + port */
		sar_rmw(0x064, 0, BIT(0));
		sar_rmw(0x078, 0, BIT(4));
		sar_rmw(0x080, 0, 1);
		sar_wait_paf_idle();
		sar_rmw(0x81c, 0x11, 0);
		/* XTM_CONNECTION::SetLinkInfo: ReservePtmVcidEntry(port 0, low prio, 4) -> vcid 0 */
		sar_wr(0x144, 0x0f);
		sar_wr(0x140, 0x10000000);
		sar_rmw(0x80c, 0xf, 0);
		/* ReserveOneMpGroup -> group 0 */
		sar_rmw(0x074, 0, 1);
		sar_rmw(0x218, 0x7, 0);
		sar_wr(0x10c0, 1 << 9);
		sar_wr(0x1040, 0);
		/* ConfigurePtmQueueShaper(queue 0, no rate): no shaping */
		sar_wr(0x1000, 0);
		/* ConfigureArbitration(queue 0, group 0, port 0, alg 1, prio 0) */
		sar_wr(0x1100, 1 << 9);
		sar_rmw(0x1400, 0xf, 0);
		sar_rmw(0x230, 0, BIT(0));
		sar_rmw(0x200, BIT(0), 0);
		/* queue 0 -> port 0 PTM: 1 with G.fast, else 3 */
		sar_wr(0x000, gfast ? 1 : 3);
		/* non-CO4 DSLAM: PTM CRC & ENET FCS */
		sar_rmw(0x800, 0x900, 0x280);
		sar_rmw(0x060, 0x4000, 0);
	} else {
		/* XTM_INTERFACE::SetLinkInfo(port 0 down) */
		sar_rmw(0x064, BIT(0), 0);
		sar_rmw(0x078, BIT(4) | BIT(16), 0);
		sar_rmw(0x09c, 0xf0000, 4 << 16);
		sar_rmw(0x080, 1, 0);
		sar_wait_paf_idle();
		sar_rmw(0x81c, 0, 0x11);
		/* SetInterfaceLinkInfo, link down */
		sar_rmw(0x090, 1, 0);
		sar_rmw(0x060, 0x40001, 0);
		/* UnreserveOneTxQueue / vcid (minimal) */
		sar_rmw(0x230, BIT(0), 0);
		sar_wr(0x140, 0);
		sar_rmw(0x80c, 0, 0xf);
		sar_rmw(0x074, 1, 0);
	}
}

static void ptm_work(struct work_struct *work)
{
	struct rdp_ptm *p = container_of(work, struct rdp_ptm, work);
	bool up = READ_ONCE(p->want_up);

	if (up == p->up)
		return;
	/* the SAR is powered and initialized on the first Showtime, not at probe: it is only needed with a DSL
	 * link, and the DSL driver itself is started on request. Tests 35/36: the sequence is safe once the
	 * image fits EVA (< 4 MiB). */
	if (!sar_ready) {
		if (!up)
			return;
		if (sar_power_up()) {
			pr_err("ptm: SAR power up failed, link ignored\n");
			return;
		}
		sar_dump("before init");
		sar_init();
		sar_ready = true;
		sar_dump("after init");
	}
	pr_info("ptm: link %s, us %u ds %u kbit/s, modulation %d\n", up ? "up" : "down", p->us_kbps,
		p->ds_kbps, p->modulation);
	sar_link(up, p->modulation == 8);
	p->up = up;
	if (up)
		netif_carrier_on(p->ndev);
	else
		netif_carrier_off(p->ndev);
	sar_dump(up ? "link up" : "link down");
}

/* called by bcm63138-dsl (symbol_get) on Showtime / link loss */
void bcm63138_runner_dsl_link(bool up, u32 us_kbps, u32 ds_kbps, int modulation)
{
	if (!rptm)
		return;
	rptm->us_kbps = us_kbps;
	rptm->ds_kbps = ds_kbps;
	rptm->modulation = modulation;
	WRITE_ONCE(rptm->want_up, up);
	schedule_work(&rptm->work);
}
EXPORT_SYMBOL_GPL(bcm63138_runner_dsl_link);


static int ptm_open(struct net_device *ndev)
{
	rx_start();
	netif_start_queue(ndev);
	return 0;
}

static int ptm_stop(struct net_device *ndev)
{
	netif_stop_queue(ndev);
	hrtimer_cancel(&ptm_timer);
	rx_stop();
	return 0;
}

static netdev_tx_t ptm_xmit(struct sk_buff *skb, struct net_device *ndev)
{
	struct rdp_ptm *p = netdev_priv(ndev);
	struct fill_ctx c = { .skb = skb, .len = skb->len, .notag = true };
	u32 rc = 0;
	int i;

	if (skb->len > 1518 || skb->len < 14 || !p->up) {
		ndev->stats.tx_dropped++;
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}
	c.flen = max(skb->len, 60u);
	spin_lock(&p->tx_lock);
	for (i = 0; i < 200; i++) {
		rc = bcm63138_rdd_tx_fill_us(c.flen, PTM_WAN_FLOW, PTM_WAN_CHANNEL, 0, 0, fill_skb, &c);
		if (rc != BL_LILAC_RDD_ERROR_CPU_TX_QUEUE_FULL)
			break;
		ptm_spins++;
		ndelay(250);
	}
	spin_unlock(&p->tx_lock);
	if (!rc && ptm_qlimit) {
		u32 o = ptm_occ();

		if (o > ptm_occ_max)
			ptm_occ_max = o;
		/* hardware flows fill this queue too: do not hold back the few CPU frames then */
		if (o >= ptm_qlimit && !READ_ONCE(fc_count)) {
			netif_stop_queue(ndev);
			ptm_stops++;
			ptm_occ_last = o;
			ptm_still = 0;
			hrtimer_start(&ptm_timer, ns_to_ktime(100000), HRTIMER_MODE_REL);
		}
	}
	if (rc) {
		if (rc == BL_LILAC_RDD_ERROR_CPU_TX_QUEUE_FULL)
			ptm_qdrops++;
		else if (rc == BL_LILAC_RDD_ERROR_BPM_ALLOC_FAIL)
			ptm_bpmfail++;
		ndev->stats.tx_dropped++;
		net_ratelimited_function(netdev_warn, ndev, "tx rc %u\n", rc);
	} else {
		ndev->stats.tx_packets++;
		ndev->stats.tx_bytes += skb->len;
	}
	dev_kfree_skb_any(skb);
	return NETDEV_TX_OK;
}

static const struct net_device_ops ptm_netdev_ops = {
	.ndo_open		= ptm_open,
	.ndo_stop		= ptm_stop,
	.ndo_start_xmit		= ptm_xmit,
	.ndo_set_mac_address	= eth_mac_addr,
	.ndo_validate_addr	= eth_validate_addr,
};

/* runner side of xtmchannel 0 / xtmflow 15 (rdpa xtmchannel_post_init -> egress_tm channel 1, xtmflow
 * _cfg_us_xtmflow_hw -> rdd_us_wan_flow_config(15, 1, fstat, 0, no bonding)); TM as the GbE WAN */
static int ptm_runner_init(void)
{
	u32 rc;

	rc = rdd_wan_channel_set(PTM_WAN_CHANNEL, RDD_WAN_CHANNEL_SCHEDULE_PRIORITY, 0);
	pr_info("ptm: wan channel %d rc %u\n", PTM_WAN_CHANNEL, rc);
	rc = rdd_rate_controller_config(PTM_WAN_CHANNEL, BL_LILAC_RDD_RATE_CONTROLLER_0, &wan_rc);
	pr_info("ptm: rate controller rc %u\n", rc);
	if (rc)
		return -EIO;
	rc = rdd_wan_tx_queue_config(PTM_WAN_CHANNEL, BL_LILAC_RDD_RATE_CONTROLLER_0, BL_LILAC_RDD_QUEUE_0, 0x400,
				     rdd_queue_profile_disabled, 0);
	pr_info("ptm: tx queue rc %u\n", rc);
	if (rc)
		return -EIO;
	rc = rdd_us_wan_flow_config(PTM_WAN_FLOW, PTM_WAN_CHANNEL, PTM_FSTAT, 0, 0, 0, 0);
	pr_info("ptm: us wan flow %d rc %u\n", PTM_WAN_FLOW, rc);
	return rc ? -EIO : 0;
}

static int ptm_create(struct platform_device *pdev)
{
	struct device_node *np = of_get_child_by_name(pdev->dev.of_node, "dsl");
	struct device_node *pmb_np;
	struct net_device *ndev;
	struct rdp_ptm *p;
	int rc;

	if (!np)
		return 0;
	if (!of_device_is_available(np)) {
		of_node_put(np);
		return 0;
	}
	ndev = alloc_etherdev(sizeof(*p));
	if (!ndev)
		return -ENOMEM;
	p = netdev_priv(ndev);
	p->ndev = ndev;
	spin_lock_init(&p->tx_lock);
	INIT_WORK(&p->work, ptm_work);
	hrtimer_setup(&ptm_timer, ptm_timer_fn, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	p->sar = devm_platform_ioremap_resource_byname(pdev, "sar");
	pmb_np = of_parse_phandle(np, "brcm,pmb", 0);
	p->pmb = pmb_np ? of_iomap(pmb_np, 0) : NULL;
	of_node_put(pmb_np);
	if (IS_ERR(p->sar) || !p->pmb) {
		dev_err(&pdev->dev, "dsl: need reg \"sar\" and brcm,pmb\n");
		free_netdev(ndev);
		return -ENODEV;
	}
	rc = ptm_runner_init();
	if (rc) {
		dev_err(&pdev->dev, "dsl: runner WAN channel setup failed\n");
		iounmap(p->pmb);
		free_netdev(ndev);
		return rc;
	}
	rptm = p;
	SET_NETDEV_DEV(ndev, &pdev->dev);
	strscpy(ndev->name, "ptm%d", IFNAMSIZ);
	ndev->netdev_ops = &ptm_netdev_ops;
	ndev->dev.of_node = np;
	ndev->hw_features = NETIF_F_SG | NETIF_F_HW_CSUM;
	ndev->features = ndev->hw_features;
	if (of_get_ethdev_address(np, ndev))
		eth_hw_addr_random(ndev);
	netif_carrier_off(ndev);
	rc = register_netdev(ndev);
	if (rc)
		goto fail;
	rptm_ndev = ndev;
	netdev_info(ndev, "runner DSL WAN (PTM over SAR port 0), mac %pM\n", ndev->dev_addr);
	return 0;
fail:
	rptm = NULL;
	iounmap(p->pmb);
	free_netdev(ndev);
	return rc;
}

static int rdp_stage4(struct platform_device *pdev, int irq)
{
	int rc, q;

	rc = rx_ring_create();
	if (rc)
		return rc;
	for (q = 0; q < 8; q++)
		rdd_eth_tx_queue_config(BL_LILAC_RDD_EMAC_ID_1, q, 0x400, 8, 0);
	rdp_post_init();
	rc = rdp_net_create(pdev, irq);
	if (rc)
		return rc;
	rc = wan_create(pdev);
	pr_info("rdp: wan rc %d\n", rc);
	rc = ptm_create(pdev);
	pr_info("rdp: dsl rc %d\n", rc);
	if (!rc)
		pr_info("rdp: hardware forwarding available, rc %d\n", fc_init(rnet->ndev, rptm_ndev, PTM_WAN_FLOW));
	return 0;
}

static int rdp_stage3(void)
{
	int rc;

	rc = rx_ring_create();
	if (rc)
		return rc;
	/* LAN TX queues as FRITZ!OS has them (live SRAM: ETH_TX_QUEUES_TABLE packet_threshold 0x400 for all
	 * queues of EMAC ids 1-4; system init leaves them at 0 = drop) - EMAC1 only here */
	{
		int q;

		for (q = 0; q < 8; q++)
			rdd_eth_tx_queue_config(BL_LILAC_RDD_EMAC_ID_1, q, 0x400, 8, 0);
	}
	dump_ring_desc("ring init");
	dump_emac("before post_init");
	rdp_post_init();
	dump_emac("after post_init");
	rx_poll(poll_s);
	dump_emac("end");
	dump_bbh_rx("end");
	dump_rdd_counters("end");
	dump_ring_desc("end");
	rdp_snapshot();
	dump_runner("end");
	pr_info("rdp: message timeouts %u\n", bcm63138_runner_msg_timeouts);
	return 0;
}

/* RDP power cycle before the runner is set up, as FRITZ!OS (GPL pmc_rdp.c pmc_rdp_init: all RDP modules into
 * reset, PowerOffDevice, PowerOnDevice, out of reset). Done until test 42 by the test init with pmbrd, now
 * here so that a plain module load (OpenWrt) gets the same state. PMB bus 1 device 7 (PMB_ADDR_RDP). */
#define RDP_PMB_ADDR		(7 | 1 << PMB_BUS_ID_SHIFT)
#define  ZONE_PWR_OFF_STATE	BIT(25)
static int rdp_power_cycle(struct device *dev)
{
	struct device_node *pmb_np = of_parse_phandle(dev->of_node, "brcm,pmb", 0);
	void __iomem *pmb = pmb_np ? of_iomap(pmb_np, 0) : NULL;
	u32 v, z0, z1;
	int i, z, ret;

	of_node_put(pmb_np);
	if (!pmb) {
		dev_err(dev, "rdp: need brcm,pmb for the RDP power cycle\n");
		return -ENODEV;
	}
	bpcm_rd(pmb, RDP_PMB_ADDR, BPCM_ZONE0, &z0);
	bpcm_rd(pmb, RDP_PMB_ADDR, BPCM_ZONE0 + 0x10, &z1);
	bpcm_rd(pmb, RDP_PMB_ADDR, BPCM_SR_CONTROL, &v);
	pr_info("rdp: pmb before: sr %08x zone0 %08x zone1 %08x\n", v, z0, z1);
	/* 1. all RDP modules into reset */
	ret = bpcm_wr(pmb, RDP_PMB_ADDR, BPCM_SR_CONTROL, 0);
	/* 2. PowerOffDevice: zone 0 pwr_dn_req, wait for pwr_off_state */
	if (!ret)
		ret = bpcm_wr(pmb, RDP_PMB_ADDR, BPCM_ZONE0, (z0 | ZONE_PWR_DN_REQ) & ~ZONE_PWR_UP_REQ);
	for (i = 0; !ret && i < 200; i++) {
		ret = bpcm_rd(pmb, RDP_PMB_ADDR, BPCM_ZONE0, &v);
		if (v & ZONE_PWR_OFF_STATE)
			break;
		usleep_range(10, 20);
	}
	pr_info("rdp: pmb power off: zone0 %08x after %d polls\n", v, i);
	/* 3. PowerOnDevice: every zone that is off */
	for (z = 0; !ret && z < 2; z++) {
		u32 off = BPCM_ZONE0 + z * 0x10;

		ret = bpcm_rd(pmb, RDP_PMB_ADDR, off, &v);
		if (ret || (v & ZONE_PWR_ON_STATE))
			continue;
		v &= ~ZONE_PWR_DN_REQ;
		v |= ZONE_DPG_CTL_EN | ZONE_PWR_UP_REQ | ZONE_MEM_PWR_CTL_EN | ZONE_BLK_RESET_ASSERT;
		ret = bpcm_wr(pmb, RDP_PMB_ADDR, off, v);
		for (i = 0; !ret && i < 200; i++) {
			ret = bpcm_rd(pmb, RDP_PMB_ADDR, off, &v);
			if (v & ZONE_PWR_ON_STATE)
				break;
			usleep_range(10, 20);
		}
		pr_info("rdp: pmb zone %d on: %08x after %d polls\n", z, v, i);
		if (!ret && !(v & ZONE_PWR_ON_STATE))
			ret = -ETIMEDOUT;
	}
	/* 4. all modules out of reset */
	if (!ret)
		ret = bpcm_wr(pmb, RDP_PMB_ADDR, BPCM_SR_CONTROL, 0xffffffff);
	bpcm_rd(pmb, RDP_PMB_ADDR, BPCM_SR_CONTROL, &v);
	pr_info("rdp: pmb power cycle rc %d, sr %08x\n", ret, v);
	iounmap(pmb);
	return ret;
}

static int rdp_probe(struct platform_device *pdev)
{
	int rc = 0, irq;

	atomic_notifier_chain_register(&panic_notifier_list, &rdp_panic_nb);
	for_each_online_cpu(rc) {
		hrtimer_setup(&beat_timer[rc], beat_fn, CLOCK_MONOTONIC, HRTIMER_MODE_REL_PINNED_HARD);
		smp_call_function_single(rc, beat_start, NULL, 1);
	}
	rc = 0;

	dma_coerce_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
	rdp_dummy_dev = &pdev->dev;
	rdp_pdev = pdev;
	irq = platform_get_irq(pdev, 0);

	bcm63138_rdp_base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(bcm63138_rdp_base))
		return PTR_ERR(bcm63138_rdp_base);
	pr_info("rdp: stage %d, RDP mapped at %px, irq %d\n", stage, bcm63138_rdp_base, irq);
	dump_runner("load");
	dump_ubus("load");

	if (stage >= 2) {
		rc = rdp_power_cycle(&pdev->dev);
		if (rc)
			return rc;
		dump_runner("after power cycle");
		rc = rdp_stage2();
	}

	if (stage >= 2) {
		msleep(1000);
		dump_runner("+1s");
		pr_info("rdp: done rc %d, message timeouts %u\n", rc, bcm63138_runner_msg_timeouts);
	}
	if (stage == 3 && !rc)
		rc = rdp_stage3();
	if (stage >= 4 && !rc)
		rc = rdp_stage4(pdev, irq);
	if (stage >= 3)
		pr_info("rdp: stage %d rc %d\n", stage, rc);
	/* stay bound even on errors: the runner keeps running with our tables in memory */
	return 0;
}

static const struct of_device_id rdp_of_match[] = {
	{ .compatible = "brcm,bcm63138-runner" },
	{ }
};

static struct platform_driver rdp_driver = {
	.probe = rdp_probe,
	.driver = {
		.name = "bcm63138-runner",
		.of_match_table = rdp_of_match,
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(rdp_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("BCM63138 runner (RDP) bring-up test");
