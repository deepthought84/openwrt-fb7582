/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef DSL_PMC_H
#define DSL_PMC_H

struct bcm_dsl;
int dsl_pmc_power_up(struct bcm_dsl *d);
int dsl_pmc_core_reset(struct bcm_dsl *d);
int dsl_pmc_mips_ctl(struct bcm_dsl *d, int core, bool on);
int dsl_pmc_afepll_rd(struct bcm_dsl *d, u32 *ch01, u32 *ch45);
int dsl_pmc_afepll_wr(struct bcm_dsl *d, u32 ch01, u32 ch45);

#endif
