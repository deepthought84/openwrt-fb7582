/* SPDX-License-Identifier: GPL-2.0 */
/* mainline replacement of bdmf/system/linux/ce/bdmf_system.h: system buffers are plain sk_buffs
 * (no Broadcom FKB/nbuff). */
#ifndef _BDMF_SYSTEM_H_
#define _BDMF_SYSTEM_H_
#include "bdmf_system_common.h"

static inline void *bdmf_sysb_data(const bdmf_sysb sysb)
{
	return ((struct sk_buff *)sysb)->data;
}
static inline uint32_t bdmf_sysb_length(const bdmf_sysb sysb)
{
	return ((struct sk_buff *)sysb)->len;
}
static inline void bdmf_dcache_inv(unsigned long addr, unsigned long size) { }
static inline void bdmf_dcache_flush(unsigned long addr, unsigned long size) { }
static inline void bdmf_sysb_free(bdmf_sysb sysb)
{
	dev_kfree_skb_any((struct sk_buff *)sysb);
}
#endif
