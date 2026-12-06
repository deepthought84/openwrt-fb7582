/* compat: RDP clock (get_rdp_freq() of clk_rst; only used for EEE timers in unimac_drv_impl1.c).
 * 700 MHz = 50 MHz * ndiv 140 / pdiv 2 / mdiv0 5 (re/RUNNER-STUDY.md). */
#ifndef BCM63138_COMPAT_CLK_RST_H
#define BCM63138_COMPAT_CLK_RST_H
static inline int get_rdp_freq(unsigned int *freq) { *freq = 700; return 0; }
#endif
