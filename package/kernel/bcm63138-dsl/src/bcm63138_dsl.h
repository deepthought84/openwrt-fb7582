/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BCM63138_DSL_H
#define BCM63138_DSL_H

#include <linux/completion.h>
#include <linux/device.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>
#include "dsl_proto.h"

/* DSL PHY control registers, relative to the "phy" region (phys 0x80656000) */
#define DSL_REG_DOORBELL	0x038	/* write 1: new command queued */
#define DSL_REG_IRQ		0x03c	/* bit0 host IRQ enable (RW), bit8 status IRQ (W1C) */
#define DSL_IRQ_ENABLE		BIT(0)
#define DSL_IRQ_STATUS		BIT(8)

#define DSL_BOOT_TIMEOUT_MS	500
#define DSL_OEM_TIMEOUT_MS	500
#define DSL_MAX_STATUS_WORDS	256
#define DSL_STATUS_LOG		1024

/*
 * Platform backend: power/reset of the DSL core and the PHY memory.
 * - avm:      AVM 4.1 kernel, uses its exported pmc_dsl_* / kerSys* symbols
 *             (first test stage: replace adsldd.ko on the stock kernel)
 * - mainline: DT + reserved-memory, PMC via direct PMB access (dsl_pmc.c)
 */
struct bcm_dsl;
struct gpio_desc;
struct dsl_backend {
	const char *name;
	int (*power_up)(struct bcm_dsl *d);
	int (*core_reset)(struct bcm_dsl *d);
	/* release (on) or assert (off) reset of PHY MIPS core 0 or 1 */
	int (*mips_ctl)(struct bcm_dsl *d, int core, bool on);
	/* low memory for the PHY's request at LMEM 0x388; returns PHY-visible phys addr */
	int (*alloc_lowmem)(struct bcm_dsl *d, u32 size, u32 *phys);
	/* optional firmware source (default: request_firmware); data stays valid until fw_put */
	int (*fw_get)(struct bcm_dsl *d, const u8 **data, size_t *size);
	void (*fw_put)(struct bcm_dsl *d, const u8 *data);
	/* optional: board AFE data (ids, chip id, cfg0/1) */
	int (*afe_info)(struct bcm_dsl *d, struct dsl_afe *a);
	/*
	 * optional: line-driver GPIOs after boot, as stock BcmXdslCoreSendAfeInfo:
	 * relay = LD relay state, ld_on = G.fast LD enable pin active.
	 */
	void (*line_driver)(struct bcm_dsl *d, bool relay, bool ld_on);
	/*
	 * optional: AFE PLL channel config (BPCM dev 0x17 words 0xb / 0xd,
	 * pllch01_cfg / pllch45_cfg); PHY config requests 10 / 11.
	 */
	int (*afepll_rd)(struct bcm_dsl *d, u32 *ch01, u32 *ch45);
	int (*afepll_wr)(struct bcm_dsl *d, u32 ch01, u32 ch45);
	/* optional: switch on the line driver's 5.3 V supply (PHY config request 9) */
	void (*ld_5v3)(struct bcm_dsl *d);
	/*
	 * optional: link state change for the data path (process context, may sleep);
	 * rates in kbit/s. Stock: BcmXtm_SetInterfaceLinkInfo() on up, rate change and down.
	 */
	void (*link_change)(struct bcm_dsl *d, bool up, u32 us_kbps, u32 ds_kbps);
};

struct dsl_status_entry {
	u32 ms;			/* jiffies in ms when received */
	u32 nwords;
	u32 w[8];		/* first words only, for debugfs */
};

struct bcm_dsl {
	struct device *dev;
	const struct dsl_backend *be;

	void __iomem *regs;	/* phy control regs */
	void __iomem *lmem;	/* DSL local memory */
	size_t lmem_size;

	void *sdram;		/* PHY memory window, host mapping */
	phys_addr_t sdram_phys;
	size_t sdram_size;
	u32 page_off;		/* sdram_phys - page base (window offset in the 8 MiB page) */
	u32 shm_next;		/* shared-memory allocator: next free offset in the page (top-down) */

	/* low-memory buffer for the PHY's request at LMEM 0x388 (optional) */
	void *lowmem;
	phys_addr_t lowmem_phys;
	size_t lowmem_size;

	const char *fw_name;
	struct dsl_fw_layout fw;
	void *img_virt;		/* SDRAM image inside the page */
	u32 img_phys;

	struct dsl_mem_ops mops;
	struct dsl_ring status_ring;
	struct dsl_ring cmd_ring;

	int irq;
	void __iomem *pmb;	/* mainline: PMB master (bus 0) */
	spinlock_t reg_lock;
	struct mutex cmd_lock;
	struct completion phy_booted;
	bool booted;
	bool running;
	u32 oem_data_addr;

	/* line start configuration (0x106/0x19c + 0x103) */
	u32 caps;		/* PHY capability word, see DSL_CAPS_* */
	u32 xdsl_cfg[4];
	struct dsl_start_cfg start_cfg;
	struct dsl_afe afe;
	struct gpio_desc *gpio_relay, *gpio_ld;	/* mainline: line-driver GPIOs (optional) */
	u32 shm_boot;
	u32 ahif_state;
	bool ahif_mode;		/* PHY asked with 0xfffffffe in config request 6 */
	/* link state, from status 0x102 info codes (stock AdslMibStatusSnooper) */
	u32 link_bits;		/* bit 0: DS rate (0x19) seen, bit 1: US rate (0x18) seen */
	u32 rate_us, rate_ds;	/* kbit/s */
	u8 modulation;		/* enum dsl_mod, from 0x102/0x09 */
	bool link_up, link_reported;
	struct work_struct link_work;
	u8 *ovh_buf[2];		/* overhead tx frames (shared SDRAM), used alternately */
	u32 ovh_phy[2];
	u8 ovh_seq, ovh_next;
	u32 ovh_rx, ovh_tx;	/* frame counts */
	bool no_afepll;		/* debug: ack AFE PLL requests without touching the PLL */		/* PHY address from config request 6, 0 = none */		/* shm_next after the boot-time allocations */

	/* last status messages, for debugfs */
	spinlock_t log_lock;
	struct dsl_status_entry log[DSL_STATUS_LOG];
	unsigned int log_head;
	u32 status_count;

	struct dentry *dbg;
};

int bcm_dsl_init(struct bcm_dsl *d);
void bcm_dsl_exit(struct bcm_dsl *d);
int bcm_dsl_boot(struct bcm_dsl *d);
void bcm_dsl_stop(struct bcm_dsl *d);
int bcm_dsl_send(struct bcm_dsl *d, const u32 *words, u32 nwords);
int bcm_dsl_start_line(struct bcm_dsl *d, int line);
/*
 * Stock order: start right after boot (__BcmAdslCoreStart), then the daemon
 * does stop + start. Only after that second start does the PHY begin training.
 */
int bcm_dsl_stop_line(struct bcm_dsl *d, int line);

void bcm_dsl_debugfs_init(struct bcm_dsl *d);
int bcm_dsl_sysfs_init(struct bcm_dsl *d);	/* mainline backend only */

#endif
