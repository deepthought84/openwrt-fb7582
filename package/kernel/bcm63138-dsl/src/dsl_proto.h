/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * BCM63138 DSL PHY host protocol: firmware image layout, shared-memory
 * rings and command encoding.
 *
 * Written from our own analysis of the stock firmware's behaviour
 * (see re/NOTES.md). Everything here is pure logic with no kernel
 * dependency, so it builds both in the kernel and in the userspace
 * tests under test/.
 *
 * All structures shared with the PHY are big-endian: the PHY is a MIPS BE core.
 */
#ifndef DSL_PROTO_H
#define DSL_PROTO_H

#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/string.h>
#else
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdbool.h>
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t s32;
#endif

/* ---- firmware image (adsl_phy.bin) ---- */

/*
 * Header word 0: annex letter in the top byte ('A' 0x41 / 'B' 0x42) | 0x200000.
 * The stock loader (AdslFileLoadImage) ignores it; we only check the constant part.
 */
#define DSL_FW_TAG_MASK		0x00ffffffu
#define DSL_FW_TAG		0x00200000u
#define DSL_FW_HDR_LEN		0x20

struct dsl_fw_layout {
	u32 lmem_off, lmem_len;		/* part copied into DSL LMEM */
	u32 sdram_off, sdram_len;	/* part copied into PHY SDRAM */
	u32 phy_sdram_addr;		/* PHY-side address of SDRAM image (LMEM word 2) */
	u32 page_size;			/* PHY SDRAM page size (LMEM word 3), 0 -> 2 MiB */
	u32 xface_off;			/* host/PHY interface struct offset in LMEM (LMEM trailer) */
	u32 sdram_footprint;		/* SDRAM size incl. bss (SDRAM trailer), >= sdram_len */
	char annex;			/* header top byte: 'A' or 'B' */
};

/* Returns 0 or a negative errno-style value (-1 bad size, -2 bad magic, -3 bad layout). */
int dsl_fw_parse(const u8 *img, size_t len, struct dsl_fw_layout *out);

/* ---- PHY memory map ---- */

#define DSL_PHY_SDRAM_BIAS	0x500000u	/* image offset inside the SDRAM page */
#define DSL_PHY_LMEM_SEG	0x19u		/* top byte of PHY addresses that point into LMEM */
#define DSL_KSEG1		0xa0000000u	/* host->PHY pointers are written uncached */

/* Offsets inside the host/PHY interface struct (at LMEM + xface_off). */
#define DSL_XF_STATUS_RING	0x00
#define DSL_XF_CMD_RING		0x18
#define DSL_XF_GFC_TABLE	0x68
#define DSL_XF_SDRAM_BASE	0x6c
#define DSL_XF_SIZE		0x70

/* LMEM words used for the PHY's low-memory request. */
#define DSL_LMEM_LOWMEM_TYPE	0x388	/* u16 BE */
#define DSL_LMEM_LOWMEM_ADDR	0x38c	/* u32 BE: size in, KSEG1 address out */

/* ---- memory placement rules ---- */

/*
 * PHY SDRAM: the firmware addresses a page of page_size bytes (8 MiB), page
 * aligned, but only uses it from the image offset (DSL_PHY_SDRAM_BIAS) to the
 * page end (image, bss, shared memory, marker in the last 8 bytes). The stock
 * box reserves just that window: 0x07d00000 + 3 MiB, page 0x07800000.
 * The host memory [phys, phys+size) must cover [page+img_off, page+page_size),
 * page = phys rounded down to page_size, and lie in the PHY's KSEG1 window.
 */
#define DSL_KSEG1_LIMIT		0x20000000u
bool dsl_phy_mem_ok(u64 phys, u64 size, u32 page_size, u32 img_off);

/*
 * Low-memory buffer requested by the PHY at LMEM 0x388/0x38c. Rules taken
 * from the stock BcmCoreAllocLowMem: allocated with a 24-bit DMA mask
 * (below 16 MiB) and rejected if ((phys + size) | phys) has bit 21 set.
 */
#define DSL_LOWMEM_LIMIT	0x01000000u
#define DSL_LOWMEM_BAD_BIT	0x00200000u
bool dsl_lowmem_ok(u64 phys, u64 size);

/* ---- rings ("flatten buffers") ---- */

enum {
	DSL_RING_START = 0,	/* first byte */
	DSL_RING_LIMIT,		/* producer wraps once write ptr reaches this */
	DSL_RING_END,		/* end of buffer (free-space calc when write >= read) */
	DSL_RING_WRAP,		/* end of valid data after a wrap */
	DSL_RING_READ,		/* consumer pointer */
	DSL_RING_WRITE,		/* producer pointer */
	DSL_RING_WORDS
};

#define DSL_RING_MARKER		0x55aa1234u	/* follows every message */
#define DSL_RING_MIN_FREE	0x18

/*
 * Access to PHY-visible memory is abstracted so that the same ring code
 * runs on ioremapped LMEM / reserved SDRAM in the kernel and on a plain
 * buffer in the tests.
 */
struct dsl_mem_ops {
	/* translate a PHY address to a host pointer, NULL if out of range */
	void *(*xlat)(void *ctx, u32 phy_addr);
	u32 (*rd32)(void *ctx, const void *p);	/* raw 32-bit read, no swap */
	void (*wr32)(void *ctx, void *p, u32 v);/* raw 32-bit write, no swap */
	void (*publish)(void *ctx);	/* write barrier before publishing a pointer */
	void *ctx;
};

struct dsl_ring {
	void *hdr;			/* 6 BE words in LMEM */
	const struct dsl_mem_ops *ops;
};

u32 dsl_ring_get(const struct dsl_ring *r, int idx);
void dsl_ring_set(const struct dsl_ring *r, int idx, u32 v);
bool dsl_ring_ready(const struct dsl_ring *r);
u32 dsl_ring_avail(const struct dsl_ring *r);

/*
 * Producer side (commands). @words are host-order words; they are written
 * big-endian, followed by the marker. Returns bytes consumed (>0), 0 if the
 * ring has no room, negative on a bad pointer.
 */
int dsl_ring_write(const struct dsl_ring *r, const u32 *words, u32 nwords);

/*
 * Consumer side (status). Copies the next message (host-order words, marker
 * stripped) into @out and advances the read pointer. Returns the number of
 * words, 0 if empty, negative on corruption (ring is then flushed as the
 * original driver does).
 * Message length is not encoded in the ring: the marker ends the message.
 */
int dsl_ring_read(const struct dsl_ring *r, u32 *out, u32 max_words);

/* ---- commands ---- */

#define DSL_LINE_SHIFT		31
#define DSL_CODE_MASK		0x0fffffffu

#define DSL_PARAM_INLINE	0x01000000u	/* 0x106 length word: data inline (else w3 = pointer) */

enum dsl_cmd_code {
	DSL_CMD_STOP		= 0x102,	/* connection stop / idle */
	DSL_CMD_START		= 0x103,	/* start / configure connection */
	DSL_CMD_SET_PARAM	= 0x106,	/* set parameter (id, value or inline data) */
	DSL_CMD_DIAG		= 0x110,
	DSL_CMD_HS_SWITCH_TIME	= 300,
};

enum dsl_status_code {
	DSL_STAT_101		= 0x101,
	DSL_STAT_CONN_INFO	= 0x102,	/* word1 = info code, word2 = value */
	DSL_STAT_103		= 0x103,
	DSL_STAT_LINK_DOWN	= 0x104,	/* stock MIB: clears the link state */
	DSL_STAT_PARAM		= 0x106,	/* word1 = param id (DSL_OVH_*), word2.. = data */
	DSL_STAT_PRINTF		= 0x110,	/* PHY printf: fmt ptr, nargs, args (diag only) */
	DSL_STAT_OEM_DATA_ADDR	= 0x116,	/* PHY boot complete, word1 = OEM data addr */
	DSL_STAT_RESET_REQ	= 0x129,	/* PHY asks the host to reset it */
	DSL_STAT_DRV_CFG_REQ	= 0x12d,	/* word1 = PHY address of a config request block */
};

/*
 * Driver config request (stock XdslCoreProcessDrvConfigRequest). Block of BE
 * words: w0 = req << 1 (bit 0 = done, set by the host), w1..w3 = arguments.
 * The PHY waits for the done bit and restarts itself (about 1 s) without it.
 */
enum dsl_cfg_req {
	DSL_CFGREQ_HOST_RD	= 4,	/* w3 = *(u32 *)w2 (host address!) */
	DSL_CFGREQ_HOST_WR	= 5,	/* *(u32 *)w2 = w3 */
	DSL_CFGREQ_AHIF_STATE	= 6,	/* w1 in: 0xfffffffe = mode 1; out: mode */
	DSL_CFGREQ_LD_5V3	= 9,	/* enable LD 5.3 V supply (BpGetAFEVR5P3PwrEnGpio) */
	DSL_CFGREQ_AFEPLL_RD	= 10,	/* out: w2 = pllch01_cfg, w3 = pllch45_cfg (AFE PLL BPCM 0xb/0xd) */
	DSL_CFGREQ_AFEPLL_WR	= 11,	/* w2 -> ch01 mdiv (byte 0), w3 -> ch45 mdiv (byte 2) */
	DSL_CFGREQ_LD_RELAY	= 12,	/* w3 == 1: relay off + LD inactive, else on + active */
	DSL_CFGREQ_LD_BOOST	= 14,	/* LD power boost, w3 == 1 on (stock: log only) */
};
#define DSL_CFGREQ_WORDS	4

/* stock BcmXdslWriteAfePLLMdiv: new register values from the current ones */
static inline u32 dsl_afepll_ch01(u32 cur, u32 mdiv)
{
	return (cur & 0xffffff00u) | (mdiv & 0xff) | 0x8000u;
}

static inline u32 dsl_afepll_ch45(u32 cur, u32 mdiv)
{
	return (cur & 0xff00ffffu) | (mdiv & 0xff) << 16 | 0x80000000u;
}

/* VDSL profile bits (cfg vdslParam), names from GPL AdslMibDef.h */
#define DSL_VDSL_8A		0x001
#define DSL_VDSL_8B		0x002
#define DSL_VDSL_8C		0x004
#define DSL_VDSL_8D		0x008
#define DSL_VDSL_12A		0x010
#define DSL_VDSL_12B		0x020
#define DSL_VDSL_17A		0x040
#define DSL_VDSL_30A		0x080
#define DSL_VDSL_35B_GUESS	0x100	/* kVdslProfileBrcmPriv1 - TO VERIFY from live trace */

/* Encodes a simple command (code + one value). Returns word count. */
int dsl_cmd_simple(u32 *w, int line, u32 code, u32 value);

/*
 * 0x103 start command (stock BcmAdslCoreConnectionStart -> AdslCoreCommandHandler
 * -> FlattenCommand). The driver keeps the command as a 31-word struct
 * (adslCoreConnectionParam, ARM little-endian layout) plus three capability
 * structs that are copied byte-swapped into a block of PHY shared memory:
 *   +0x000 g992p3 (ADSL2, 0x1ce)  +0x1ce g992p5 (ADSL2+, 0x1ce)  +0x39c g993p2 (VDSL2, 0x1c)
 * The wire format depends on the PHY capability word (adslCorePhyDesc+0x1c),
 * which the stock driver derives from the firmware version string
 * (AdslCoreExtractPhyInfo, not ported yet).
 */
#define DSL_CAPS_ANXA_7_18	0x027b9fb1u	/* read from the running 7.18 anxa driver */
#define DSL_CAPS_G992P3		0x01		/* low byte bits used by FlattenCommand */
#define DSL_CAPS_G992P5_A	0x02
#define DSL_CAPS_G992P5_B	0x08
#define DSL_CAPS_SHARED_P3	0x10
#define DSL_CAPS_SHARED_P5	0x20
#define DSL_CAPS_EXT_U16	0x100
#define DSL_CAPS_G993P2		0x400
#define DSL_CAPS_AFE_ID0		0x20000		/* AFE descriptor carries afe id 0 (else id 1) */
#define DSL_CAPS_DUAL_MIPS	0x80000		/* start PHY MIPS core 1 after boot (chip rev B0) */

#define DSL_G992P3_LEN		0x1ce
#define DSL_G993P2_LEN		0x1c
#define DSL_START_CONN_WORDS	31
#define DSL_START_MAX_WORDS	32

struct dsl_start_cfg {
	u32 conn[DSL_START_CONN_WORDS];	/* adslCoreConnectionParam, host values */
	u8 g992p3[DSL_G992P3_LEN];	/* ARM little-endian byte image */
	u8 g992p5[DSL_G992P3_LEN];
	u16 g993p2_h[2];		/* g993p2: u16 x2 ... */
	u32 g993p2_w[6];		/* ... u32 x6 (w0 = VDSL profile mask) */
};

/* Size of the shared-memory block (0 if the firmware takes no shared block). */
u32 dsl_start_shared_size(u32 caps);
/* Fill the shared block (big-endian, as seen by the PHY). */
void dsl_start_build_shared(const struct dsl_start_cfg *c, u32 caps, u8 *dst);
/*
 * Build the 0x103 command words (host values; the ring stores them big-endian).
 * shared_phy = PHY address of the shared block (|0xa0000000 is applied here).
 * Returns the word count.
 */
int dsl_start_build_cmd(const struct dsl_start_cfg *c, int line, u32 caps, u32 shared_phy,
			u32 *w);

/* ---- AFE info, sent after boot (stock BcmXdslCoreSendAfeInfo) ---- */

#define DSL_CMD_SNR_FILTER	0x118	/* stock AdslCoreSendFilterSNRMarginCmd: {0x118, 0xff} */
#define DSL_CMD_AFE_ID		0x157	/* VDSL afe id */
/*
 * Overhead (eoc) channel in Showtime (stock capture, re/capture/stock-ovh-frames.log). Both ends poll
 * each other; the host has to answer the CO's requests itself or the CO drops the line (~35 s).
 *   PHY -> host 0x106/0x66 {0x09 << 24 | seq << 16 | len, frame bytes inline (BE words)}: frame from CO
 *   host -> PHY 0x106/0x64 {flags | seq << 16 | len, KSEG1 host address of the frame}: frame to CO,
 *               seq = host's own 8-bit counter, flag 0x08 on the first fragment, fragments <= 0x100
 *   PHY -> host 0x106/0x67 {seq << 16 | len, PHY addr} sent; 0x106/0x65 {0x02 << 24 | ..} more follows
 * Frame: 2 header bytes (fixed per message type), command, sub-command, data, CRC-16/X25 (LE).
 */
/* status 0x102 info codes (word1), from the stock MIB (AdslMibStatusSnooper) */
#define DSL_INFO_MODULATION	0x09	/* word2 = modulation bit, see dsl_mod_from_info() */
#define DSL_INFO_US_RATE	0x18	/* word2 = upstream rate, kbit/s */
#define DSL_INFO_DS_RATE	0x19	/* word2 = downstream rate, kbit/s */
#define DSL_INFO_RESET_A	0x36	/* clears the link state */
#define DSL_INFO_RESET_B	0x1de	/* clears the link state */

/* stock MIB modulation number (dslVars 0x1b09 & 0xf) for a 0x102/0x09 value; 0 = other/unknown */
enum dsl_mod { DSL_MOD_UNKNOWN = 0, DSL_MOD_VDSL2 = 7, DSL_MOD_GFAST = 8 };
static inline enum dsl_mod dsl_mod_from_info(u32 v)
{
	return v == 0x02000000 ? DSL_MOD_VDSL2 : v == 0x04000000 ? DSL_MOD_GFAST : DSL_MOD_UNKNOWN;
}

#define DSL_OVH_TX		0x64	/* host -> PHY */
#define DSL_OVH_TX_MORE		0x65	/* PHY -> host */
#define DSL_OVH_RX		0x66	/* PHY -> host */
#define DSL_OVH_TX_DONE		0x67	/* PHY -> host */
#define DSL_OVH_FIRST		0x08000000u
#define DSL_OVH_FRAG_MAX	0x100
#define DSL_OVH_CMD_CNT		0x05	/* management counter read: req 00 11 05 01, resp 04 19 05 81 */
#define DSL_OVH_CNT_RESP_LEN	70

u16 dsl_crc16_x25(const u8 *p, unsigned int len);
/* append the CRC to frame[0..len) (room for 2 more bytes needed); returns the new length */
unsigned int dsl_ovh_finish(u8 *frame, unsigned int len);
/* counter read response, counters[16] (host order); returns DSL_OVH_CNT_RESP_LEN */
unsigned int dsl_ovh_build_cnt_resp(u8 *out, const u32 *counters);

#define DSL_PARAM_AFE_DESC	0x16f	/* 0x106 param: AFE descriptor in shared memory */
#define DSL_AFE_DESC_LEN	0xb4
#define DSL_AFE_ID_DEFAULT	0x40808100u	/* stock fallback when no id is known */

struct dsl_afe {
	u32 chip_id;		/* PERF chip id register (0x631380b0 on the 7582) */
	u32 id[2];		/* board AFE ids (BpGetDslPhyAfeIds), 0 = none */
	u32 cfg0, cfg1;		/* afeChidIdConfig0/1 */
};

/* stock BcmXdslCoreGetAfeBoardId validity check of one board AFE id */
bool dsl_afe_id_valid(u32 id);
/* value for the 0x157 command; returns false if the stock driver sends none */
bool dsl_afe_cmd_id(const struct dsl_afe *a, u32 *val);
/* afe id put into the descriptor (depends on caps) */
u32 dsl_afe_desc_id(const struct dsl_afe *a, u32 caps);
/* 0xb4-byte descriptor as the PHY reads it (big-endian) */
void dsl_afe_build_desc(const struct dsl_afe *a, u32 caps, u8 *dst);

static inline u32 dsl_status_code(u32 word0) { return word0 & DSL_CODE_MASK; }
static inline int dsl_status_line(u32 word0) { return word0 >> DSL_LINE_SHIFT; }

#endif
