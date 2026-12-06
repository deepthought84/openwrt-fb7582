/* SPDX-License-Identifier: GPL-2.0 */
/* ARM part of Broadcom's bcm_mm.h (kernel case), with a real struct device for the DMA API */
#ifndef _BCM_MM_H_
#define _BCM_MM_H_
#include <linux/dma-mapping.h>
extern struct device *rdp_dummy_dev;
#define CACHE_TO_NONCACHE(x)			(x)
#define NONCACHE_TO_CACHE(x)			(x)
#define CACHED_MALLOC_ATOMIC(_size)		kmalloc(_size, GFP_ATOMIC)
#define CACHED_MALLOC(_size)			kmalloc(_size, GFP_KERNEL)
#define CACHED_FREE(ptr)			kfree((void *)ptr)
#define NONCACHED_MALLOC_ATOMIC(_size, _pp)	dma_alloc_coherent(rdp_dummy_dev, _size, _pp, GFP_ATOMIC)
#define NONCACHED_MALLOC(_size, _pp)		dma_alloc_coherent(rdp_dummy_dev, _size, _pp, GFP_KERNEL)
#define NONCACHED_FREE(size, _ptr, _phys)	dma_free_coherent(rdp_dummy_dev, size, _ptr, _phys)
/* runner memory (mc + tm) is no-map in the DT and memremap()ed write-combined by runner_main.c:
 * translate through glue/compat.c, which knows that mapping and falls back to the linear map */
phys_addr_t bcm63138_v2p(const volatile void *addr);
void *bcm63138_p2v(phys_addr_t phys);
#define VIRT_TO_PHYS(_addr)			bcm63138_v2p((const volatile void *)(_addr))
#define PHYS_TO_CACHED(_addr)			bcm63138_p2v((phys_addr_t)(_addr))
#define PHYS_TO_UNCACHED(_addr)			bcm63138_p2v((phys_addr_t)(_addr))
#define DMA_CACHE_LINE				dma_get_cache_alignment()
#endif
