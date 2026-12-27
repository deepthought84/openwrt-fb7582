/* SPDX-License-Identifier: GPL-2.0 */
#ifndef FLOW_H
#define FLOW_H
/* hardware forwarding of bridged PPPoE, see flow.c */
extern bool fc_on;
extern int fc_count;
extern void __iomem *bcm63138_rdp_base;
extern uint8_t *ContextTableBase;
int fc_init(struct net_device *eth, struct net_device *dsl, u32 wan_flow);
void __fc_rx(const u8 *p, unsigned int len, unsigned int bp, bool us);

static inline void fc_rx(const u8 *p, unsigned int len, unsigned int bp, bool us)
{
	if (READ_ONCE(fc_on))
		__fc_rx(p, len, bp, us);
}
#endif
