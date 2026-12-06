/* compat: UniMAC block of the 63138 (63138_map_part.h: UNIMAC_BASE 0x802d4000), as an offset
 * into the ioremapped RDP window (RDP 0x80200000, DEVICE_ADDRESS adds the mapping). */
#ifndef BCM63138_COMPAT_MAP_PART_H
#define BCM63138_COMPAT_MAP_PART_H
#define UNIMAC_BASE         (RDP_BASE + 0x000d4000)
#define UNIMAC_CFG_BASE     UNIMAC_BASE + 0x00000000
#define UNIMAC_MIB_BASE     UNIMAC_BASE + 0x00006000
#define UNIMAC_TOP_BASE     UNIMAC_BASE + 0x00007800
#endif
