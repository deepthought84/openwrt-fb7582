/* SPDX-License-Identifier: GPL-2.0 */
/* Force-included into every Broadcom RDP source: replaces bl_os_wraper.h and the
 * Broadcom kernel headers (63138_map_part.h, bcm_mm.h, bdmf_system.h) for mainline. */
#ifndef RDP_COMPAT_H
#define RDP_COMPAT_H
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/interrupt.h>
#include <linux/delay.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <linux/netdevice.h>
#include <linux/skbuff.h>
#include <linux/platform_device.h>
#include <linux/string.h>
#include <linux/io.h>
#include <linux/dma-mapping.h>

#define _BL_OS_WRAPER_H_
#define BL_ZERO_REG(reg)	do { *(unsigned int *)reg = 0; } while (0)
#define ONE_SEC_IN_NANO		1000000000
#define BL_LILAC_IRQ_BASE	0x70
#define BL_ASSERT(x)

/* RDP register window, ioremapped by glue/runner_main.c (phys 0x80200000, 1 MiB) */
extern void __iomem *bcm63138_rdp_base;
#define RDP_PHYS_BASE	0x80200000
#define RDP_BASE	0	/* offsets; DEVICE_ADDRESS() adds bcm63138_rdp_base */
/* glue/runner_main.c: clean CPU caches (L1 + outer L2) for a buffer the runner will read */
void bcm63138_runner_dma_clean(void *buf, unsigned int len);
/* time stamps and TX profile for the mainline TX path (bcm63138_rdd_tx_fill in rdd_cpu.c) */
unsigned long long bcm63138_ns(void);
struct bcm63138_tx_prof {
	unsigned long long n, qfull, bpmfail, bpm_ns, fill_ns, clean_ns, desc_ns;
};
extern struct bcm63138_tx_prof bcm63138_tx_prof;

#endif
