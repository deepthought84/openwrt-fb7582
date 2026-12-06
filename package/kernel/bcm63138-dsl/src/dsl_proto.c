// SPDX-License-Identifier: GPL-2.0-only
/*
 * BCM63138 DSL PHY host protocol - pure logic (no hardware access).
 * See dsl_proto.h and re/NOTES.md for the format descriptions.
 */
#include "dsl_proto.h"

static u32 be32_at(const u8 *p)
{
	return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3];
}

static u32 swab32_(u32 v)
{
	return v << 24 | (v & 0xff00) << 8 | (v >> 8 & 0xff00) | v >> 24;
}

/* Read the {~X, X} trailer in the last 8 bytes of a part. */
static bool fw_trailer(const u8 *part, u32 len, u32 *x)
{
	u32 inv, val;

	if (len < 8)
		return false;
	inv = be32_at(part + len - 8);
	val = be32_at(part + len - 4);
	if ((u32)(inv + val) != 0xffffffffu)
		return false;
	*x = val;
	return true;
}

int dsl_fw_parse(const u8 *img, size_t len, struct dsl_fw_layout *out)
{
	const u8 *lmem;

	if (len < DSL_FW_HDR_LEN)
		return -1;
	if ((be32_at(img) & DSL_FW_TAG_MASK) != DSL_FW_TAG)
		return -2;
	out->annex = (char)(be32_at(img) >> 24);

	out->lmem_off  = be32_at(img + 4);
	out->lmem_len  = be32_at(img + 8);
	out->sdram_off = be32_at(img + 12);
	out->sdram_len = be32_at(img + 16);

	if (out->lmem_len < 16 ||
	    (u64)out->lmem_off + out->lmem_len > len ||
	    (u64)out->sdram_off + out->sdram_len > len)
		return -3;

	lmem = img + out->lmem_off;
	out->phy_sdram_addr = be32_at(lmem + 8);
	out->page_size = be32_at(lmem + 12);
	if (!out->page_size)
		out->page_size = 0x200000;	/* driver default */

	/* Interface offset: the original only accepts values <= 0x9ff90. */
	if (!fw_trailer(lmem, out->lmem_len, &out->xface_off) ||
	    out->xface_off > 0x9ff90)
		return -3;

	out->sdram_footprint = out->sdram_len;
	{
		u32 fp;

		if (fw_trailer(img + out->sdram_off, out->sdram_len, &fp) &&
		    fp > out->sdram_len)
			out->sdram_footprint = fp;
	}
	out->sdram_footprint = (out->sdram_footprint + 15) & ~15u;

	/* Image must fit in its page, leaving 8 bytes for the reserved marker. */
	if ((out->phy_sdram_addr & (out->page_size - 1)) + (u64)out->sdram_footprint + 8 >
	    out->page_size)
		return -3;
	return 0;
}

/* ---- memory placement rules ---- */

bool dsl_phy_mem_ok(u64 phys, u64 size, u32 page_size, u32 img_off)
{
	u64 page;

	if (!page_size || (page_size & (page_size - 1)) || img_off >= page_size)
		return false;
	page = phys & ~(u64)(page_size - 1);
	return phys <= page + img_off && phys + size >= page + page_size &&
	       page + page_size <= DSL_KSEG1_LIMIT;
}

bool dsl_lowmem_ok(u64 phys, u64 size)
{
	/* exact stock condition, plus the 24-bit DMA mask the stock driver relies on */
	return size && phys + size <= DSL_LOWMEM_LIMIT &&
	       !(((phys + size) | phys) & DSL_LOWMEM_BAD_BIT);
}

/* ---- rings ---- */

u32 dsl_ring_get(const struct dsl_ring *r, int idx)
{
	return swab32_(r->ops->rd32(r->ops->ctx, (u32 *)r->hdr + idx));
}

void dsl_ring_set(const struct dsl_ring *r, int idx, u32 v)
{
	r->ops->wr32(r->ops->ctx, (u32 *)r->hdr + idx, swab32_(v));
}

/* The PHY fills in the ring descriptors itself once it has booted. */
bool dsl_ring_ready(const struct dsl_ring *r)
{
	return dsl_ring_get(r, DSL_RING_START) &&
	       dsl_ring_get(r, DSL_RING_LIMIT) &&
	       dsl_ring_get(r, DSL_RING_END);
}

u32 dsl_ring_avail(const struct dsl_ring *r)
{
	u32 rd = dsl_ring_get(r, DSL_RING_READ);
	s32 n = (s32)(dsl_ring_get(r, DSL_RING_WRITE) - rd);

	if (n < 0)
		n = (s32)(dsl_ring_get(r, DSL_RING_WRAP) - rd);
	return n < 0 ? 0 : (u32)n;
}

int dsl_ring_write(const struct dsl_ring *r, const u32 *words, u32 nwords)
{
	const struct dsl_mem_ops *o = r->ops;
	u32 rd = dsl_ring_get(r, DSL_RING_READ);
	u32 wr = dsl_ring_get(r, DSL_RING_WRITE);
	u32 bytes = nwords * 4 + 4;	/* + marker */
	s32 space = (s32)(rd - wr);
	u32 next, i;
	u32 *dst;

	if (space < 1)
		space = (s32)(dsl_ring_get(r, DSL_RING_END) - wr);
	else
		space -= 1;
	if (space < DSL_RING_MIN_FREE || (u32)space < bytes)
		return 0;

	next = wr + bytes;
	/*
	 * Deviation from the original driver: if this write would wrap while the
	 * consumer still sits at START, the original writes the message but never
	 * publishes it (silently lost). We refuse instead and let the caller retry.
	 */
	if (next >= dsl_ring_get(r, DSL_RING_LIMIT) &&
	    rd == dsl_ring_get(r, DSL_RING_START))
		return 0;

	dst = o->xlat(o->ctx, wr);
	if (!dst)
		return -1;
	for (i = 0; i < nwords; i++)
		o->wr32(o->ctx, dst + i, swab32_(words[i]));
	o->wr32(o->ctx, dst + nwords, swab32_(DSL_RING_MARKER));
	o->publish(o->ctx);

	if (next < dsl_ring_get(r, DSL_RING_LIMIT)) {
		dsl_ring_set(r, DSL_RING_WRITE, next);
	} else {
		dsl_ring_set(r, DSL_RING_WRAP, next);
		dsl_ring_set(r, DSL_RING_WRITE, dsl_ring_get(r, DSL_RING_START));
	}
	return bytes;
}

int dsl_ring_read(const struct dsl_ring *r, u32 *out, u32 max_words)
{
	const struct dsl_mem_ops *o = r->ops;
	u32 avail = dsl_ring_avail(r);
	u32 rd, n, maxn, next;
	const u32 *src;

	if (!avail)
		return 0;
	rd = dsl_ring_get(r, DSL_RING_READ);
	src = o->xlat(o->ctx, rd);
	if (!src)
		goto corrupt;

	/*
	 * Deviation: the original decodes the length per status code
	 * (UnflattenStatus) and then checks the marker. Until we have that
	 * table we scan for the marker, which is equivalent unless a payload
	 * word happens to equal the marker. TODO: per-code length table.
	 */
	maxn = avail / 4;
	for (n = 0; n < maxn; n++) {
		u32 w = swab32_(o->rd32(o->ctx, src + n));

		if (w == DSL_RING_MARKER)
			break;
		if (n < max_words)
			out[n] = w;
	}
	if (n == maxn || n > max_words)
		goto corrupt;

	next = rd + n * 4 + 4;
	if (next >= dsl_ring_get(r, DSL_RING_LIMIT))
		next = dsl_ring_get(r, DSL_RING_START);
	dsl_ring_set(r, DSL_RING_READ, next);
	return (int)n;

corrupt:
	/* same recovery as the original: drop everything */
	dsl_ring_set(r, DSL_RING_READ, dsl_ring_get(r, DSL_RING_WRITE));
	return -1;
}

/* ---- commands ---- */

int dsl_cmd_simple(u32 *w, int line, u32 code, u32 value)
{
	w[0] = (u32)(line & 1) << DSL_LINE_SHIFT | code;
	w[1] = value;
	return 2;
}

/* ---- 0x103 start command ---- */

/* fields of the ARM little-endian struct, independent of host byte order */
static u32 conn_u16(const struct dsl_start_cfg *c, u32 off)
{
	u32 w = c->conn[off / 4];

	return (off & 2) ? w >> 16 : w & 0xffff;
}

static u32 conn_u8(const struct dsl_start_cfg *c, u32 off)
{
	return (c->conn[off / 4] >> (8 * (off & 3))) & 0xff;
}

u32 dsl_start_shared_size(u32 caps)
{
	u32 n;

	if (!(caps & DSL_CAPS_SHARED_P3))
		return 0;
	n = (caps & DSL_CAPS_SHARED_P5) ? 2 * DSL_G992P3_LEN : DSL_G992P3_LEN;
	if (caps & DSL_CAPS_G993P2)
		n += DSL_G993P2_LEN;
	return n + 0x10;	/* stock allocates 0x10 extra */
}

static void put_be16(u8 *p, u32 v) { p[0] = v >> 8; p[1] = v; }
static void put_be32(u8 *p, u32 v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

/* swap n u16 at off (LE image -> BE), stock BlockShortRev */
static void swap16(u8 *p, u32 off, u32 n)
{
	u32 i;

	for (i = 0; i < n; i++) {
		u8 t = p[off + 2 * i];

		p[off + 2 * i] = p[off + 2 * i + 1];
		p[off + 2 * i + 1] = t;
	}
}

/* stock G992p3DataPumpCapabilitiesCopy */
static void g992p3_copy(u8 *dst, const u8 *src)
{
	static const u16 one[] = { 0x0e, 0x10, 0x12, 0x54, 0x56, 0x58, 0x5a, 0x9c, 0x1ca };
	static const u16 sixteen[] = { 0x14, 0x34, 0x5c, 0x7c };
	static const u16 four[] = {
		0xaa, 0xb2, 0xba, 0xc2, 0xd2, 0xda, 0xe2, 0xea, 0xfa, 0x102, 0x10a, 0x112,
		0x11a, 0x122, 0x12a, 0x132, 0x13a, 0x142, 0x152, 0x15a, 0x162, 0x16a, 0x17a,
		0x182, 0x18a, 0x192, 0x1a2, 0x1aa, 0x1b2, 0x1ba,
	};
	u32 i;

	memcpy(dst, src, DSL_G992P3_LEN);
	for (i = 0; i < sizeof(one) / sizeof(one[0]); i++)
		swap16(dst, one[i], 1);
	for (i = 0; i < sizeof(sixteen) / sizeof(sixteen[0]); i++)
		swap16(dst, sixteen[i], 16);
	for (i = 0; i < sizeof(four) / sizeof(four[0]); i++)
		swap16(dst, four[i], 4);
}

void dsl_start_build_shared(const struct dsl_start_cfg *c, u32 caps, u8 *dst)
{
	u32 i, n = dsl_start_shared_size(caps);

	if (!n)
		return;
	memset(dst, 0, n);
	g992p3_copy(dst, c->g992p3);
	if (caps & DSL_CAPS_SHARED_P5)
		g992p3_copy(dst + DSL_G992P3_LEN, c->g992p5);
	if (caps & DSL_CAPS_G993P2) {
		u8 *v = dst + 2 * DSL_G992P3_LEN;

		put_be16(v, c->g993p2_h[0]);
		put_be16(v + 2, c->g993p2_h[1]);
		for (i = 0; i < 6; i++)
			put_be32(v + 4 + 4 * i, c->g993p2_w[i]);
	}
}

/* stock FlattenCommand, case 0x103 */
int dsl_start_build_cmd(const struct dsl_start_cfg *c, int line, u32 caps, u32 shared_phy,
			u32 *w)
{
	static const u16 ext[] = { 0x4c, 0x4e, 0x50, 0x52 };
	static const u16 p3[] = { 0x2c, 0x2e, 0x30, 0x32 };
	static const u16 p5[] = { 0x38, 0x3a, 0x3c, 0x3e };
	static const u16 p2[] = { 0x44, 0x46, 0x48, 0x4a };
	u32 cb = caps & 0xff;
	int n = 0, i;

	w[n++] = (u32)(line & 1) << DSL_LINE_SHIFT | DSL_CMD_START;
	w[n++] = c->conn[1];
	w[n++] = c->conn[2];
	w[n++] = conn_u8(c, 0x56);
	w[n++] = conn_u16(c, 0x54);
	if (caps & DSL_CAPS_EXT_U16)
		for (i = 0; i < 4; i++)
			w[n++] = conn_u16(c, ext[i]);
	if (cb & DSL_CAPS_G992P3) {
		for (i = 0; i < 4; i++)
			w[n++] = conn_u16(c, p3[i]);
		w[n++] = c->conn[10];
	}
	if (cb & (DSL_CAPS_G992P5_A | DSL_CAPS_G992P5_B)) {
		for (i = 0; i < 4; i++)
			w[n++] = conn_u16(c, p5[i]);
		w[n++] = c->conn[13];
	}
	if (cb & DSL_CAPS_SHARED_P5) {
		for (i = 0; i < 4; i++)
			w[n++] = conn_u16(c, p2[i]);
		w[n++] = c->conn[16];
	}
	w[n++] = c->conn[4];
	w[n++] = c->conn[3];
	w[n++] = c->conn[5];
	w[n++] = conn_u16(c, 0x1c);
	if (cb & DSL_CAPS_SHARED_P3)
		w[n++] = shared_phy | 0xa0000000u;
	if (cb & DSL_CAPS_SHARED_P5)
		w[n++] = (shared_phy + DSL_G992P3_LEN) | 0xa0000000u;
	if ((caps & DSL_CAPS_G993P2) && (c->conn[2] & 0x2000000))
		w[n++] = (shared_phy + 2 * DSL_G992P3_LEN) | 0xa0000000u;
	return n;
}

/* ---- AFE info ---- */

bool dsl_afe_id_valid(u32 id)
{
	return id && (id >> 28) - 1 < 9 && ((id & 0x1ffffff) >> 21) - 1 < 6;
}

static u32 afe_type7(u32 id)
{
	return (id >> 28) == 7 ? (id & 0x0fffffff) | 0x40000000 : id;
}

bool dsl_afe_cmd_id(const struct dsl_afe *a, u32 *val)
{
	if ((a->id[0] & 0x1e00000) >= 0xa00000)
		return false;
	*val = a->id[1];
	if ((a->id[0] >> 28) == 7)	/* stock: type of id 0 decides */
		*val = (*val & 0x0fffffff) | 0x40000000;
	return true;
}

u32 dsl_afe_desc_id(const struct dsl_afe *a, u32 caps)
{
	u32 id;

	if (caps & DSL_CAPS_AFE_ID0) {
		id = a->id[0];
		if ((id >> 28) == 7 && (id & 0x1e00000) < 0xa00000)
			id = (id & 0x0ffc7fff) | 0x60000000;
	} else {
		id = afe_type7(a->id[1]);
	}
	return id ? id : DSL_AFE_ID_DEFAULT;
}


void dsl_afe_build_desc(const struct dsl_afe *a, u32 caps, u8 *dst)
{
	memset(dst, 0, DSL_AFE_DESC_LEN);
	put_be16(dst + 0, 1);			/* version */
	put_be16(dst + 2, DSL_AFE_DESC_LEN);
	put_be32(dst + 4, a->chip_id);
	put_be32(dst + 8, dsl_afe_desc_id(a, caps));
	put_be32(dst + 12, a->cfg0);
	put_be32(dst + 16, a->cfg1);
}

u16 dsl_crc16_x25(const u8 *p, unsigned int len)
{
	u16 c = 0xffff;
	int i;

	while (len--) {
		c ^= *p++;
		for (i = 0; i < 8; i++)
			c = c & 1 ? (c >> 1) ^ 0x8408 : c >> 1;
	}
	return c ^ 0xffff;
}

unsigned int dsl_ovh_finish(u8 *frame, unsigned int len)
{
	u16 c = dsl_crc16_x25(frame, len);

	frame[len] = c & 0xff;
	frame[len + 1] = c >> 8;
	return len + 2;
}

unsigned int dsl_ovh_build_cnt_resp(u8 *out, const u32 *counters)
{
	int i;

	out[0] = 0x04;
	out[1] = 0x19;
	out[2] = DSL_OVH_CMD_CNT;
	out[3] = 0x81;
	for (i = 0; i < 16; i++)
		put_be32(out + 4 + 4 * i, counters[i]);
	return dsl_ovh_finish(out, 68);
}
