# Ethernet / runner path: values copied rather than derived

Same goal as bcm63138-dsl/UNEXPLAINED.md: every value the drivers write is explained (standard, GPL source,
decompiled stock code, or measurement). Status: Explained = meaning and origin known; Partly = origin known
(GPL/stock), meaning not fully known; Open = neither. Paths are shortened:
GPL = dl/avm-gpl/x/kernel, RDD = GPL/rdp/projects/DSL_63138/drivers/rdd, ML = openwrt-test/linux-6.18.66,
dec = re/rdpa-dec2 (decompiled rdpa.ko). Longer derivations: re/UNEXPLAINED-NOTES.md §5-7.

## Runner glue (glue/runner_main.c)

| # | Where | Value | Source / meaning | Status |
|---|-------|-------|------------------|--------|
| R1 | rdp_enable_ubus_masters (117) | REQ_CNTRL max_pkt_len 0x90, endian_mode LB (1); HP hp_en, hp_cnt_high/total {1,2}, {11,13}, {1,6}+hp_comb for masters 1-3; EN = 1 | Same values, same order as GPL/shared/opensource/drivers/bcm_misc_hw_init_impl1.c:178-231 (rdp_ubus.h field names). Why these HP counts: not documented. | Partly |
| R2 | rdp_stage2 dpi_cfg (203-213) | mtu 1536, headroom 40, runner_freq 700, lp 0, tm/mc base and size | mtu/headroom from the live rdpa config (FRITZ!OS). 700 MHz = 50 MHz * ndiv 140 / pdiv 2 / mdiv0 5 (matches EVA micro_sec_val 0x2bb = 699). lp = UtilGetChipIsLP() = 0. | Explained |
| R3 | rdp_stage2 system init | interrupt masks 0, WAN channels 0..16 set (0,0,0) + rate limiter off, us_wan_flow_config(0,0,0,1,0,0,0), reason->queue 0 for 64 reasons x 3, eth tx queues of EMAC 1-4 = (0, profile 8, counter 0), policer(0,-1,{0,0}), switch port map 2..8 -> 0,1,2,3,4,5,7, lookup map i->i (0-8, 0xb, 0xd), headroom 40, BPM source ports 0xe,0xf,1,2,0 | Call for call as in FRITZ!OS's system_data_path_init (dec/system_data_path_init.c:39-111). Meaning of each argument comes from the GPL rdd prototypes (RDD/rdd_tm.c, rdd_cpu.c). The us_wan_flow and policer arguments are not decoded field by field. | Partly |
| R4 | rdp_post_init | EMAC0 init, unimac_cfg 1, rx/tx off, max frame 2048; EMAC1 same + rx/tx on + backpressure_ext 1 | GPL bcm_misc_hw_init_impl1.c:282-295 (Broadcom's own comment there: "Why do we set the max frame len here 'hard-coded' ??? FIXME"). | Explained (copied verbatim) |
| R5 | wan_tm_init (1421) | rdd_wan_channel_set(0, RDD_WAN_CHANNEL_SCHEDULE_PRIORITY = 0, peak mode 0) | Channel 0 = RDD_WAN1_CHANNEL_BASE (Ethernet WAN). Priority scheduling between rate controllers (RDD/rdd_defs.h:435). rdpa does the same in rdpa_rdd_top_sched_create (dec:30). | Explained |
| R6 | wan_rc (1406) | sustain 0, peak {rate 125000000, limit 0x4000}, peak_weight 0 | rdpa passes sustain = af_rate >> 3 (B/s), peak rate = be_rate >> 3, peak limit = burst / 250, weight = w << 8 or 0x800 (dec/rdpa_rdd_qtm_ctl_modify.c:75-87). 125000000 B/s = 1 Gbit/s line rate. rdd turns it into budget per 4 ms period (RDD/rdd_runner_defs.h:104, rdd_common.h:842-845, mantissa 14 bits, exponents 1/4/7 at rdd_data_structures.h:74-76). 0x4000 corresponds to a 4 096 000-byte rdpa burst. Its effect in the microcode is not checked. peak_weight 0 differs from rdpa's 0x800 default (only one RC, so it should not matter). | Partly |
| R7 | wan_tm_init (1427) | rdd_wan_tx_queue_config(0, RC0, Q0, 0x400, rdd_queue_profile_disabled = 8, counter 0) | 0x400 = RDPA_ETH_TX_PRIORITY_QUEUE_THRESHOLD 1024 (GPL/rdp/drivers/rdpa_gpl/include/rdpa_egress_tm.h:66) and FRITZ!OS's live LAN queue thresholds. 8 = WRED off (RDD/rdd_defs.h:976). rdpa uses the same call (dec/rdpa_rdd_tx_queue_create.c:60). | Explained |
| R8 | rdp_stage3/4 | rdd_eth_tx_queue_config(EMAC1, q 0..7, 0x400, 8, 0) | As R7. FRITZ!OS live SRAM has 0x400 for EMAC 1-4. | Explained |
| R9 | rx_ring_create (463, 466) | descriptor word 2 = buffer phys & 0x7fffffff (bit 31 = owner 0 = runner); rdd_ring_init(0, 0, phys, entries, 16, irq id 0, 0) | Ring descriptor: entries 11 bits, entry size 5 bits, interrupt bit 1 << id, ring pointer (RDD/rdd_cpu.c:1263-1286, rdd_data_structures_auto.h:5743-5749). 16-byte BE descriptors, ownership bit (FRITZ!OS rdp_cpu_ring_create_ring_ex, re/rdpa-dec). Buffer phys must be < 2 GiB (RAM is 512 MiB). | Explained |
| R10 | RX descriptor parse (557-564, 961) | w0 len bits 0-13, src bridge port 14-18, checksum ok 19, flow id 20-31; w1 reason bits 25-30 | GPL/rdp/drivers/rdp_subsystem/BCM96838/rdp_cpu_ring_defs.h:83-113 (identical to our bcm/rdp_cpu_ring_defs.h). Bridge port values: rdd BL_LILAC_RDD_*_BRIDGE_PORT (WAN1 = 1). | Explained |
| R11 | RX_BUF_SIZE 2048 | per-entry buffer | Our choice: >= mtu 1536 + headroom. The runner writes at most mtu bytes. Not cross-checked against the microcode's write offset. | Partly |
| R12 | wan_xmit | frames < 60 padded to 60, > 1518 dropped; 200 retries x 250 ns on queue full | 60 = IEEE 802.3 minimum frame without FCS, 1518 = max tagged frame without FCS. The retry budget (50 us) is our choice, not measured. | Partly |
| R13 | wan_phy_power | SPHY_CTRL (switch REG+0x2c): on = PHY_RESET pulse with IDDQ_BIAS/EXT_PWR_DOWN/IDDQ_GLOBAL_PWR/CK25_DIS clear, 21 us; off = EXT_PWR_DOWN\|IDDQ_BIAS\|PHY_RESET, 1 ms, then CK25_DIS | Bits RESET 5, EXT_PWR_DOWN 1, IDDQ_BIAS 0, PHYAD 12:8 in GPL/shared/opensource/include/bcm963xx/63138_map_part.h:5901-5909. Sequence and bits 3 (IDDQ_GLOBAL_PWR) and 4 (CK25_DIS) as ML bcm_sf2.c bcm_sf2_gphy_enable_set. Bits 3/4 are not in the 63138 header (its QPHY_CTRL has CK25_DIS at bit 7). Observed values: 0xc00 on, 0xc33 off (test 26). | Partly |
| R14 | blast/test TX, tag_port fallback (515, 808, 864, 1117) | Broadcom tag 0x20 00 00 (1 << port) | Ingress tag for the SF2 IMP, opcode 1 (bits 31-29), as ML net/dsa/tag_brcm.c. Only without DSA. | Explained |

## CPU TX descriptors (bcm/rdd_cpu.c)

| # | Where | Value | Source / meaning | Status |
|---|-------|-------|------------------|--------|
| T1 | bcm63138_rdd_tx_fill_us (939-944) | word 1: BPM buffer number (bits 0-14), payload offset (headroom + 18) / 2 (bits 16-22), US fast TX queue = index of the WAN TX queue descriptor (bits 23-31); word 0: length + 4 (0-13), src bridge port SPARE_0 = 12 (14-18), tx_queue 0 (19-21), upstream gem flow = wan flow 0 (19-26), command 0 = EGRESS_PORT_PACKET (28-30), valid (31) | Field for field the rdd_runner_buffer + egress_enq + rdpa_dir_us branch of GPL rdd_cpu_tx (RDD/rdd_cpu.h:1123-1204). Field positions from RDD/rdd_data_structures_auto.h:1678-1788. DDR_PACKET_PAYLOAD_OFFSET = LILAC_RDD_PACKET_DDR_OFFSET = 18 (rdd_runner_defs.h:116, rdd_data_structures.h:64). SPARE_0_SRC_PORT 12 (rdd_runner_defs.h:521). Wakeup: fast runner B, CPU_TX_FAST_THREAD_NUMBER 0 (:181). TX_QUEUE and GEM_FLOW overlap in bits 19-21. Both are 0, as in Broadcom's code. | Explained |
| T2 | all TX fill variants (780, 859, 939) | packet length + 4 | Every GPL CPU-TX path adds 4 (RDD/rdd_cpu.c:766, rdd_cpu.h:1180, :1378, :1519, :1661). Most likely the FCS the UniMAC appends, but no GPL comment says so. | Partly |
| T3 | bcm63138_rdd_tx_fill (LAN, 855) and the copy of rdd_cpu_tx_write_eth_packet (775) | LAG_PORT_PTI = 1 | Copied from RDD/rdd_cpu.c:761 (also rdd_cpu.h:1512) with Broadcom's comment "assuming this function is only used by 63138/63148 CFE, we hardcode 1 to lag_port_pti". What the field selects is unknown. It works for EMAC1 (tests 15-33). | Open |

## bcm_sf2 / b53 patch (openwrt-test/patches/0001)

| # | Where | Value | Source / meaning | Status |
|---|-------|-------|------------------|--------|
| S1 | REG offsets | CNTRL 0, STATUS 4, DIR_DATA 8/0xc, SWITCH_REV 0x18, PHY_REV 0x1c, SPHY_CNTRL 0x2c, LED 0x90-0xa0, CROSSBAR 0xac, RGMII_11 0xc8 | EthernetSwitchReg, 63138_map_part.h:5878-5951. Box read: SWITCH_REV 0x04010300, PHY_REV 0xf005f002 (re/ETHERNET-STUDY.md:18). | Explained |
| S2 | crossbar (REG+0xac) | 0x44: P3 (bits 2:0) <- ext 4 (GPHY3), P4 (5:3) <- ext 0 (SERDES), runner WAN (8:6) <- ext 1 (single GPHY) | 5x3 layout and external port numbers: GPL bcmenet_runner.c:595-610; internal order {SF2 p3, SF2 p4, runner}: :646. Value equals FRITZ!OS (ETHERNET-STUDY.md). Bits 9/10 (software WAN link status for the LED) are left as they are. | Explained |
| S3 | SPHY_CNTRL | not touched by bcm_sf2 on the 63138 | The single GPHY is the runner's (crossbar ext 1). Test 25: bcm_sf2's gphy_enable_set(false) left it at 0xc33 and the WAN link never came up. | Explained (measured) |
| S4 | IMP (port 8) STS_OVERRIDE | 0xfb = MII_SW_OR 0x80 \| GMII_SPEED_UP_2G 0x40 \| TXFLOW 0x20 \| RXFLOW 0x10 \| 1000M 0x08 \| FDX 0x02 \| LINK 0x01 | ML bcm_sf2.c:894-920 + bcm_sf2_regs.h:219-252, with "pause" in the DT fixed-link. Same bits in GPL bcmmii.h:264-278. 2G is valid on the SF2: bcmsw.c:351-353 writes IMP_LINK_OVERRIDE_2000FDX = 0xcb (= FRITZ!OS value). Broadcom leaves flow control off there ("FIXME: Enabling flow control creates some issues"). We turn it on because of test 22 (see Measured). | Explained (measured) |
| S5 | b53 chip entry | enabled_ports 0x10f, arl_bins 4, arl_buckets 1024, imp_port 8, vlans 4096, 95-style regs | Copied from the BCM7445/4908 entries (same SF2 core). Ports 0-3 + 8 = box ports. ARL size not checked against the 63138. | Partly |
| S6 | ML code run for the new type | per-queue pause threshold 32, ACB XOFF 24 per queue, ACB_EN \| ACB_ALGORITHM, ACB flush 2 bits | ML bcm_sf2.c:340-350, :959-970. 63138 Broadcom uses ACB_ALGORITHM2 (enet Makefile:62-64), layout bit 0 EN, bit 1 algorithm, flush bits 2-4 (bcmmii_xtn.h:141-171). ML clears only 2 of the 3 flush bits. Threshold values are 7445 defaults, not 63138 ones. | Partly |
| S7 | num_cfp_rules 256, core_reg_align 0 | | Copied from bcm_sf2_4908_data. CFP is not used. | Partly |

## bcm7xxx GPHY (openwrt-test/patches/0002)

| # | Where | Value | Source / meaning | Status |
|---|-------|-------|------------------|--------|
| P1 | PHY_ID_BCM63138 0x600d85c0, mask 0xfffffff0 | | PHY ID read from the box, the same on PHYs 8-12 (re/ETHERNET-STUDY.md:76). | Explained |
| P2 | AFE writes (rev 0xf0 via switch PHY_REVISION -> E0+ path) | AFE_RXCONFIG_1 0x9b2f, AFE_TX_CONFIG 0x0431, AFE_VDCA_ICTRL_0 0xa7da, AFE_HPF_TRIM_OTHERS 0x00e3, CORE_BASE1E 0x0010, DSP_TAP10 0x011b, R/RC_CAL reset | ML bcm7xxx.c:90-120 (case 0xf0 at :175) = Broadcom 63138 phy_adjust_afe (GPL/shared/opensource/drivers/bcm_ethsw_impl1.c:269-305), value for value. Broadcom also writes BMCR 0x9140 + 100 us before, and CORE_BASE1E/CAL reset only on the base PHY. | Explained |
| P3 | single GPHY (PHY 12, WAN) | no AFE writes | Broadcom applies phy_adjust_afe to the single PHY too (bcm_ethsw_impl1.c:401-402). We attach PHY 12 with of_phy_connect(flags 0), so bcm7xxx takes rev from the PHY ID low nibble (0) and skips the AFE block. The WAN link works (test 25: TX 870-881, RX 706-941 Mbit/s), but the AFE trim is missing. **Risk.** | Open |

## DTS (openwrt-test/bcm63138-avm-fritzbox-7582.dts)

| # | Where | Value | Source / meaning | Status |
|---|-------|-------|------------------|--------|
| D1 | switch reg core 0x80000, reg 0xc0000+0x1a0, MDIO 0xc03c0 | | SF2_PHYS_BASE = REG_BASE + 0x80000, REG = +0x40000, MDIO = +0x403c0, ACB +0x40600 (63138_map_part.h:121, 327-332, 5973). 0x1a0 covers up to led_wan_ctrl 0x19c. | Explained |
| D2 | intrl2_0/1 0xc0340/0xc0380, fcb 0xc0400 | | Analogy only: 7445/4908 put INTRL2 at +0x40340/+0x40380 (ML bcm4908.dtsi:225-236). The 4908 has FCB directly below ACB (0x40600/0x40800), and our 0x40400 copies that rule. Not in any 63138 header. Read-only dump in test 23 looked plausible. | Partly |
| D3 | interrupts | SF2 GIC_SPI 58/59 level, runner SPI 46 edge, DSL SPI 40 level | INTERRUPT_ID_SF2_0/1 = 64 + 26/27 = 90/91, RUNNER_0 = 64 + 14 = 78, VDSL = 64 + 8 = 72 (63138_intr.h:48-49, 93, 99, 111-112); SPI = id - 32. Runner edge: FRITZ!OS /proc/interrupts. SF2 level: from the 4908/7445 bindings, not checked on the 63138. | Partly |
| D4 | runner reg 0x200000 size 0x100000 | | RDP_PHYS_BASE = REG_BASE + 0x200000 (63138_map_part.h:124); 1 MiB = RDP_SIZE. | Explained |
| D5 | rdp-mc 0x05200000 + 8 MiB, rdp-tm 0x05a00000 + 34 MiB, no-map | | Same addresses and sizes as FRITZ!OS's reservations (re/NOTES.md "Facts read from the box"). mc directly below tm so data_path_init can merge them. no-map + WC mapping: test 20. Sizes come from the stock board params. Not checked that the runner needs this much. | Partly |
| D6 | rdp-snap 0x07e00000, ramoops 0x07f00000 | | Test scaffolding only. Remove for production. | Explained |
| D7 | local-mac-address 02:63:13:80:00:01/02 | | Locally administered test addresses. The urlader MAC is not read yet. | Explained (placeholder) |

## DSL data path: runner WAN channel 1 + SAR (glue/runner_main.c, tests 35-38)

SAR register blocks (63138_map_part.h:5308-5345): 0x060 TX control, 0x080 RX control (0x0ac = LED config),
0x140 RX VCAM, 0x200 shaper, 0x300 RX packet buffer, 0x500/0x580 header templates, 0x600 MIB, 0x800 RX PAF,
0x900 bonding, 0x1000 TMU extended. Single registers inside the blocks are not named in any GPL header; the
sequences are the decompiled stock bcmxtmcfg (re/decomp/bcmxtmcfg-ns), register for register.

| # | Where | Value | Source / meaning | Status |
|---|-------|-------|------------------|--------|
| X1 | PTM_WAN_FLOW 15, PTM_FSTAT 0xf3, PTM_WAN_CHANNEL 1 | rdd_us_wan_flow_config(15, 1, 0xf3, 0, 0, 0, 0) | Flow = MAX_CIRCUIT_TYPES 16 * queue 0 + XCT_PTM 15; fstat = XCT_PTM << 4 \| FSTAT_PTM_ENET_FCS \| FSTAT_PTM_CRC; channel = xtmchannel 0 + 1 (RDD_WAN0_CHANNEL_BASE). Stock rdpa xtmchannel/xtmflow config (RUNNER-STUDY.md). Rate controller and TX queue as R6/R7. | Explained |
| X2 | sar_power_up | PMB bus 1 dev 6, zone power-on (DPG_CTL_EN, PWR_UP_REQ, MEM_PWR_CTL_EN, BLK_RESET_ASSERT), SR_CONTROL 0xffffff01 -> 0xffffff00 | GPL pmc_drv.h PMB_ADDR_SAR, pmc_sar_power_up = PowerOnDevice + pmc_sar_soft_reset. Box: cap 0x101 (1 zone). | Explained |
| X3 | sar_init | 0x814 = 0x400640, 0x800 bits 22:16 = 4, 0x060 \|= 0x803e00, 0x090 \|= 0x400, 0x80c/0x330/0x334 = all ones, 0x09c = 0x200000, 0x07c/0x064 = 0, 0x0a4 = 0xffff, 0x100-0x1bc cleared, 0x67c = 1, 0x050/0x054 = all ones, 0x350/0x354 = 0 | XTM_PROCESSOR::Initialize (non-bonded) from the decompile. Bit meanings unknown. 0x600-0x6bc are the MIB block (read once to clear, as stock); 0x050/0x054 all ones looks like clearing interrupt status, not verified. | Open (copied) |
| X4 | sar_init header templates | 0x500 + i: length 10/8/4/2, 0x580: LLC/SNAP AAAA0300 80C20007, AAAA0300 0800, FEFE03CF | ATM encapsulation headers (RFC 2684 bridged/routed LLC, PPPoA LLC). Unused with PTM, written because stock does. | Explained |
| X5 | sar_intf_init (4 ports) | 0x060/0x090 bit 4 + port, 0x080 + 4 port \|= 0x1fe and bit 3 cleared, 0x09c bit 8 + port, 0x81c \|= 0x11 << port | XTM_INTERFACE::Initialize(port, 1, 4, 0). Per-port enables; bit meanings unknown. | Open (copied) |
| X6 | sar_link up | ReconfigureSAR(0, PTM): 0x960/0x968 0x4440444, 0x810 0x40ffff, 0x934/0x938 0x5050505, 0x93c 0xf, 0x828 bits 23:8 cleared; G.fast: 0x800 bits 0+3 and 0x060 bit 11 cleared (else set); 0x064 \|= 0x7000780, 0x22c 0x3200, 0x228 400, 0x07c 0x20 | XTM_PROCESSOR::ReconfigureSAR + SetInterfaceLinkInfo. 0x07c = max(0x20, 200 MHz / line rate / 4), always 0x20 at our rates (decompile). Others unknown. | Open (copied) |
| X7 | sar_link up, connection | vcid 0: 0x144 0x0f, 0x140 0x10000000, 0x80c low nibble cleared; MP group 0: 0x074 bit 0, 0x218 bits 2:0 cleared, 0x10c0 1 << 9, 0x1040 0; shaper 0x1000 0; arbitration 0x1100 1 << 9, 0x1400 low nibble 0, 0x230 bit 0, 0x200 bit 0 cleared; 0x000 = 1 (G.fast) or 3; 0x800: bits 8 + 11 cleared, 7 + 9 set ("non-CO4 DSLAM: PTM CRC + ENET FCS" in the decompile) | XTM_CONNECTION::SetLinkInfo, ReservePtmVcidEntry, ReserveOneMpGroup, ConfigurePtmQueueShaper (no rate), ConfigureArbitration(alg 1, prio 0). Field meanings from the function names, bit layout unknown. Tests 36-38: registers equal stock after link-up except X8/X9. | Partly |
| X8 | TX queues | 1 queue (0x4230 = 0x01) | Stock 0x7f = 7 queues (one per priority, created by the AVM xtm config). One queue is enough for one PTM connection without QoS. Matters only for upstream QoS. | Explained (difference known) |
| X9 | LED config 0x0ac | not written (0) | Stock 0x1b = SARLEDCFG_LNK \| INT_LED \| MODE_TRAFFIC \| LED_EN (63138_map_part.h:5331-5345): SAR drives the internet LED, on with link, blinking with traffic. The 7582 LEDs are driven by AVM's LED driver; whether this LED output is wired is not checked. | Partly |
| X10 | SAR bring-up timing | power + init on the first Showtime (ptm_work), not at probe | Our choice: keeps the SAR out of the boot path. Stock initializes at xtm create. Test 37/38: auto-init works. | Explained |
| X11 | ptm_xmit | frames < 60 padded, > 1518 dropped, retries as R12 | As R12/T1, with flow 15 / channel 1. | Partly |

## Measured choices (explained by measurement, re/RUNNER-STUDY.md)

| Parameter | Default | Evidence |
|-----------|---------|----------|
| napi_threaded (runner_main.c:653) | 1 | Test 27: RX in softirq 714-926 Mbit/s (core 100%), RPS no help, threaded 950-954 (TCP line rate). Test 28: 934-963 in 5/5 runs, 0 retrans. |
| rx_entries (337) | 2047 (hardware max, 11-bit field) | Test 19: 128 entries -> 205-289 host retrans per 64 MiB. Test 20: 512 (Broadcom NETDEV_CPU_RX_QUEUE_SIZE, GPL bcmenet_runner.h:122) -> 0 drops without threaded NAPI. Test 29: 512 + threaded NAPI -> ~38k ring drops, iperf3 RX 905 with 53-101 retrans. Test 30: 2047 -> 0 ring drops, RX 908-914, TX 934-936. |
| tx_qlimit (677) | 64 | Test 20/21: without a limit the CPU overruns the runner (box retrans 234-809, blast loses ~15000/20000). Test 29b: qlimit 64 -> 2-5 retrans, 128/256 -> 1-4 (one outlier 1296), off -> 74-353. |
| rx_devsync (357) | 0 | Test 33: devsync 1 RX 862-875 (retrans 8-14), devsync 0 890-898 (0 retrans). The copy path only reads the buffer, so the lines stay clean and the invalidate before the next read (rx_sync_cpu) is enough. Not valid for rx_zc (which maps every fragment itself). |
| rx_zc | 0 (copy) | Tests 31/32: zero-copy 842-855 vs copy 908-914 (full 2 KB invalidate per new fragment). |
| rx_ip_align | 2 | Test 32: 0 -> 1.18 M alignment fixups, -5%. |
| tx_mode / tx_csum | 1 + SG/HW_CSUM | Test 19: mode 0 656 Mbit/s, mode 1 + checksum during copy 725-768. |
| IMP 0xfb (2G + pause) | | Test 22: 0xcb (FRITZ!OS, no FC) TCP 692-775 + 316-738 retrans, blast ~50% lost; 0xbb/0xfb/0x8b 854-882, 0 retrans, blast 20013/20013. 0xfb best RX (898, 0 retrans). |
| ptm_qlimit | 64 | Test 38: no limit, 4-stream upload, data path died (cause open, not reproduced: tests 40/41 without limit filled the queue to ~1015 frames / ~1046 BPM buffers, all thresholds 15K, and survived). Test 39/40: 64 -> uploads 149-151 Mbit/s (line 160), queue max 65, BPM in use <= 88, 0 drops. 64 frames = ~5 ms at 160 Mbit/s. |
| WAN TM (R5-R7) | | Test 25: WAN TX 870-881, RX 706-941 Mbit/s, qdrops 0. The rate controller does not limit 1 Gbit/s. |
