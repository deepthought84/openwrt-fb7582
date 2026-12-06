// SPDX-License-Identifier: GPL-2.0
/* bdmf / Broadcom kernel functions used by the RDP sources, on mainline */
#include "rdp_compat.h"
#include "bdmf_system.h"

void *bdmf_alloc(size_t size)
{
	return kmalloc(size, GFP_ATOMIC);
}

void bdmf_free(void *p)
{
	kfree(p);
}

/* Broadcom's reserved-memory lookup ("tm" = runner packet buffers + tables). Filled in by
 * runner_main.c from the device tree before data_path_init(). Returns the kernel (linear map) address. */
void *bcm63138_tm_virt;
u32 bcm63138_tm_size;

/* runner memory (mc + tm, one write-combined mapping, see runner_main.c rdp_mem_map) */
void *bcm63138_rdpmem_virt;
phys_addr_t bcm63138_rdpmem_phys;
u32 bcm63138_rdpmem_size;

phys_addr_t bcm63138_v2p(const volatile void *addr)
{
	uintptr_t a = (uintptr_t)addr, b = (uintptr_t)bcm63138_rdpmem_virt;

	if (b && a >= b && a < b + bcm63138_rdpmem_size)
		return bcm63138_rdpmem_phys + (a - b);
	return virt_to_phys((const volatile void *)addr);
}

void *bcm63138_p2v(phys_addr_t phys)
{
	if (bcm63138_rdpmem_virt && phys >= bcm63138_rdpmem_phys &&
	    phys < bcm63138_rdpmem_phys + bcm63138_rdpmem_size)
		return bcm63138_rdpmem_virt + (phys - bcm63138_rdpmem_phys);
	return phys_to_virt(phys);
}

int BcmMemReserveGetByName(char *name, void **addr, uint32_t *size)
{
	if (strcmp(name, "tm") || !bcm63138_tm_virt)
		return -1;
	*addr = bcm63138_tm_virt;
	*size = bcm63138_tm_size;
	return 0;
}
