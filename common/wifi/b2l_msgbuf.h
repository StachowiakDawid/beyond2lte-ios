/* SPDX-License-Identifier: BSD-2-Clause
 * The message rings between the host and the BCM4375's firmware ("msgbuf",
 * PCIe IPC revision 6 and 7): third Wi-Fi milestone.
 *
 * After b2l_brcm.h has started the firmware, its shared structure names a
 * ring-info block in the chip's RAM. The host supplies the memory of five
 * rings and tells the firmware where they are:
 *
 *   H2D 0  control submit   ioctl requests, buffer posts, flow ring create
 *   H2D 1  rx post          empty buffers for received frames
 *   D2H 2  control complete ioctl answers, events, flow ring answers
 *   D2H 3  tx complete      one status per transmitted frame
 *   D2H 4  rx complete      one item per received frame
 *   H2D 2+ flow rings       frames to transmit (one ring is used here)
 *
 * Each ring has a write and a read index in the chip's RAM, 16 bits each;
 * the writer advances the write index and rings a doorbell register of the
 * chip's PCIe core, the reader advances the read index. Nothing here takes
 * an interrupt: b2l_mb_poll() is called every millisecond and looks at the
 * three completion rings.
 *
 * All ring and buffer memory is one region of host RAM that the chip reaches
 * by DMA; struct b2l_dma describes it and copies in and out of it (the
 * kernel maps it uncached, so it must only be touched through those
 * functions). What is sent in which field follows Linux's brcmfmac with the
 * BCM4375 changes of this phone's postmarketOS port: bcmdhd's ring depths,
 * the host capability word, no rev-5 ring-update buffer, a second doorbell
 * after host-ready.
 *
 * No locking in here: the caller serializes every entry point.
 */
#ifndef B2L_MSGBUF_H
#define B2L_MSGBUF_H
#include "b2l_pcie.h"

struct b2l_dma {
	void *ctx;
	void (*put)(void *ctx, uint32_t off, const void *src, uint32_t n);
	void (*get)(void *ctx, uint32_t off, void *dst, uint32_t n);
	void (*zero)(void *ctx, uint32_t off, uint32_t n);
	uint64_t pa;                 /* bus address of offset 0 */
	uint32_t bytes;
};
#define B2L_MB_DMA_BYTES          0x200000u

enum { B2L_MB_CTRL_SUB, B2L_MB_RXPOST, B2L_MB_CTRL_CPL, B2L_MB_TX_CPL, B2L_MB_RX_CPL, B2L_MB_RINGS };
#define B2L_MB_FLOW_RING_ID       2u           /* the first flow ring follows the two H2D rings */
#define B2L_MB_FLOW_DEPTH         512u
#define B2L_MB_FLOW_ITEM          48u

#define MB_GEN_STATUS             0x01
#define MB_RING_STATUS            0x02
#define MB_FLOW_CREATE            0x03
#define MB_FLOW_CREATE_CPL        0x04
#define MB_FLOW_DELETE            0x05
#define MB_FLOW_DELETE_CPL        0x06
#define MB_IOCTL_REQ              0x09
#define MB_IOCTL_ACK              0x0A
#define MB_IOCTL_RESP_POST        0x0B
#define MB_IOCTL_CPL              0x0C
#define MB_EVENT_POST             0x0D
#define MB_EVENT                  0x0E
#define MB_TX_POST                0x0F
#define MB_TX_STATUS              0x10
#define MB_RX_POST                0x11
#define MB_RX_CPL                 0x12
#define MB_D2H_MAILBOX_DATA       0x24

#define B2L_MB_CTL_BYTES          8192u        /* an ioctl's buffer, an event's buffer */
#define B2L_MB_PKT_BYTES          2048u
#define B2L_MB_RESP_BUFS          8u
#define B2L_MB_EVENT_BUFS         8u
#define B2L_MB_RX_MAX             511u
#define B2L_MB_TX_SLOTS           128u
#define B2L_MB_ID_IOCTL_REQ       0xFFFEu
#define B2L_MB_ID_RESP            0x1000u
#define B2L_MB_ID_EVENT           0x2000u
#define B2L_MB_IOCTL_MS           2000u
#define B2L_MB_TRAP_BYTES         4096u

/* Shared structure fields beyond those of b2l_brcm.h. */
#define MB_SHARED_SCRATCH_LEN     52u
#define MB_SHARED_SCRATCH_ADDR    56u
#define MB_SHARED_TRAP_ADDR       88u
#define MB_FLAG_DMA_INDEX         0x00010000u
#define MB_FLAG_2BYTE_INDEX       0x00100000u
#define MB_FLAG_HOSTRDY_DB1       0x10000000u
#define MB_HOSTCAP_HOSTRDY        0x00000400u
#define MB_HOSTCAP_DS_NO_OOB_DW   0x00001000u
#define MB_HOSTCAP_EXT_TRAP       0x00020000u
#define MB_HOSTCAP_UR_NO_TRAP     0x00800000u
#define MB_D2H_FWHALT             0x10000000u

/* The PCIe core's registers (BAR0 with its window on that core). */
#define MB_REG_MAILBOXINT         0x48u
#define MB_REG_MAILBOXMASK        0x4Cu
#define MB_REG_H2D_DB0            0x140u
#define MB_REG_H2D_DB1            0x144u
#define MB_REG64_MAILBOXINT       0xC30u       /* core revision 64 and later */
#define MB_REG64_MAILBOXMASK      0xC34u
#define MB_REG64_H2D_DB0          0xA20u
#define MB_REG64_H2D_DB1          0xA24u

struct b2l_mb_ring {
	uint32_t base, depth, item;  /* offset in the DMA region, items, bytes per item */
	uint32_t w_addr, r_addr;     /* of the 16-bit indices, in the chip's RAM */
	uint16_t w, r;
	bool dirty;                  /* H2D: items written, index not yet published */
};

struct b2l_mb_stats {
	uint32_t polls, ioctls, events, rx, rx_bad, tx, tx_done, tx_failed, tx_dropped, unknown;
};

struct b2l_mb {
	const struct b2l_pcie_io *hw;
	const struct b2l_dma *dma;
	/* from the run that started the firmware */
	uint32_t shared, flags, ram_base, ram_size, pcie2_base;
	uint8_t pcie2_rev, version;
	uint32_t reg_int, reg_mask, reg_db0, reg_db1;
	uint32_t ring_info, h2d_w, h2d_r, stride, max_flow;
	uint32_t d2h_mb_addr;
	struct b2l_mb_ring ring[B2L_MB_RINGS], flow;
	uint32_t off_scratch, off_trap, off_ioctl, off_resp, off_event, off_rx, off_tx, off_flow;
	uint32_t rx_bufs, rx_offset;
	/* the one ioctl in flight */
	uint16_t trans;
	bool ioctl_wait, ioctl_done;
	int32_t ioctl_status;
	uint8_t *ioctl_out;
	uint32_t ioctl_cap, ioctl_len;
	/* the one flow ring */
	bool flow_open, flow_wait, flow_done;
	int32_t flow_status;
	uint8_t tx_busy[B2L_MB_TX_SLOTS];
	uint32_t tx_next;
	bool up, in_poll;
	const char *dead;            /* why nothing more is done, or NULL */
	struct b2l_mb_stats stats;
	/* upcalls, both with the frame in mb->work */
	void *up_ctx;
	void (*on_event)(void *ctx, const uint8_t *packet, uint32_t len);
	void (*on_rx)(void *ctx, const uint8_t *frame, uint32_t len);
	uint8_t work[B2L_MB_CTL_BYTES];
};

#define b2l_mb_log(mb, ...) ((mb)->hw->log((mb)->hw->ctx, __VA_ARGS__))

static inline uint32_t b2l_mb_tcm_rd(struct b2l_mb *mb, uint32_t a) { return mb->hw->rd(mb->hw->ctx, B2L_PCIE_BAR2, a); }
static inline void b2l_mb_tcm_wr(struct b2l_mb *mb, uint32_t a, uint32_t v) { mb->hw->wr(mb->hw->ctx, B2L_PCIE_BAR2, a, v); }
static inline uint16_t b2l_mb_idx_rd(struct b2l_mb *mb, uint32_t a) { return mb->hw->rd16(mb->hw->ctx, B2L_PCIE_BAR2, a); }
static inline void b2l_mb_idx_wr(struct b2l_mb *mb, uint32_t a, uint16_t v) { mb->hw->wr16(mb->hw->ctx, B2L_PCIE_BAR2, a, v); }
static inline uint32_t b2l_mb_reg_rd(struct b2l_mb *mb, uint32_t off) { return mb->hw->rd(mb->hw->ctx, B2L_PCIE_BAR0, off); }
static inline void b2l_mb_reg_wr(struct b2l_mb *mb, uint32_t off, uint32_t v) { mb->hw->wr(mb->hw->ctx, B2L_PCIE_BAR0, off, v); }

static inline void b2l_mb_put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void b2l_mb_put32(uint8_t *p, uint32_t v) { b2l_mb_put16(p, v); b2l_mb_put16(p + 2, v >> 16); }
static inline void b2l_mb_put64(uint8_t *p, uint64_t v) { b2l_mb_put32(p, (uint32_t)v); b2l_mb_put32(p + 4, (uint32_t)(v >> 32)); }
static inline uint32_t b2l_mb_get16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static inline uint32_t b2l_mb_get32(const uint8_t *p) { return b2l_mb_get16(p) | b2l_mb_get16(p + 2) << 16; }

static inline bool
b2l_mb_in_ram(const struct b2l_mb *mb, uint32_t addr, uint32_t bytes)
{
	return addr >= mb->ram_base && bytes <= mb->ram_size && addr - mb->ram_base <= mb->ram_size - bytes;
}

static inline bool
b2l_mb_link(struct b2l_mb *mb)
{
	uint32_t state = mb->hw->rd(mb->hw->ctx, B2L_PCIE_ELBI, ELBI_LINK_STATE) & 0x1f;

	if (b2l_pcie_ltssm_up(state)) {
		return true;
	}
	if (mb->dead == NULL) {
		b2l_mb_log(mb, "msgbuf: LINK DOWN (ltssm 0x%x); the chip is not touched any more\n", state);
		mb->dead = "the PCIe link went down";
	}
	return false;
}

/* ---- rings ------------------------------------------------------------------ */

/* Room for one more item on a host-to-device ring. */
static inline bool
b2l_mb_h2d_room(struct b2l_mb *mb, struct b2l_mb_ring *ring)
{
	if ((uint16_t)((ring->w + 1) % ring->depth) != ring->r) {
		return true;
	}
	ring->r = b2l_mb_idx_rd(mb, ring->r_addr);
	if (ring->r >= ring->depth) {
		mb->dead = "the firmware wrote a ring index outside its ring";
		return false;
	}
	return (uint16_t)((ring->w + 1) % ring->depth) != ring->r;
}

static inline bool
b2l_mb_h2d_put(struct b2l_mb *mb, struct b2l_mb_ring *ring, const uint8_t *item)
{
	if (mb->dead != NULL || !b2l_mb_h2d_room(mb, ring)) {
		return false;
	}
	mb->dma->put(mb->dma->ctx, ring->base + ring->w * ring->item, item, ring->item);
	ring->w = (uint16_t)((ring->w + 1) % ring->depth);
	ring->dirty = true;
	return true;
}

/* Publish the write indices of the rings written to, then one doorbell. */
static inline void
b2l_mb_h2d_commit(struct b2l_mb *mb)
{
	struct b2l_mb_ring *rings[3] = { &mb->ring[B2L_MB_CTRL_SUB], &mb->ring[B2L_MB_RXPOST], &mb->flow };
	bool any = false;

	for (unsigned i = 0; i < 3; i++) {
		if (rings[i]->dirty) {
			b2l_mb_idx_wr(mb, rings[i]->w_addr, rings[i]->w);
			rings[i]->dirty = false;
			any = true;
		}
	}
	if (any) {
		b2l_mb_reg_wr(mb, mb->reg_db0, 1);
	}
}

static inline uint64_t
b2l_mb_pa(const struct b2l_mb *mb, uint32_t off)
{
	return mb->dma->pa + off;
}

/* The three kinds of empty buffer handed to the firmware. */
static inline bool
b2l_mb_post_ctl(struct b2l_mb *mb, uint8_t type, uint32_t id, uint32_t off)
{
	uint8_t m[40] = { 0 };

	m[0] = type;
	b2l_mb_put32(m + 4, id);
	b2l_mb_put16(m + 8, B2L_MB_CTL_BYTES);
	b2l_mb_put64(m + 16, b2l_mb_pa(mb, off));
	return b2l_mb_h2d_put(mb, &mb->ring[B2L_MB_CTRL_SUB], m);
}

static inline bool
b2l_mb_post_rx(struct b2l_mb *mb, uint32_t slot)
{
	uint8_t m[32] = { 0 };

	m[0] = MB_RX_POST;
	b2l_mb_put32(m + 4, slot + 1);
	b2l_mb_put16(m + 10, B2L_MB_PKT_BYTES);
	b2l_mb_put64(m + 24, b2l_mb_pa(mb, mb->off_rx + slot * B2L_MB_PKT_BYTES));
	return b2l_mb_h2d_put(mb, &mb->ring[B2L_MB_RXPOST], m);
}

/* ---- device to host --------------------------------------------------------- */

static inline void
b2l_mb_ctrl_item(struct b2l_mb *mb, const uint8_t *m)
{
	uint32_t id = b2l_mb_get32(m + 4), len;
	int32_t status = (int16_t)b2l_mb_get16(m + 8);

	switch (m[0]) {
	case MB_IOCTL_ACK:
		break;
	case MB_IOCTL_CPL:
		len = b2l_mb_get16(m + 12);
		if (id < B2L_MB_ID_RESP || id >= B2L_MB_ID_RESP + B2L_MB_RESP_BUFS) {
			b2l_mb_log(mb, "msgbuf: ioctl answer names buffer 0x%x, not one of ours\n", id);
			mb->stats.unknown++;
			break;
		}
		if (mb->ioctl_wait && b2l_mb_get16(m + 14) == mb->trans) {
			mb->ioctl_status = status;
			mb->ioctl_len = len < mb->ioctl_cap ? len : mb->ioctl_cap;
			if (mb->ioctl_len && mb->ioctl_out != NULL) {
				mb->dma->get(mb->dma->ctx, mb->off_resp + (id - B2L_MB_ID_RESP) * B2L_MB_CTL_BYTES, mb->ioctl_out, mb->ioctl_len);
			}
			mb->ioctl_done = true;
		} else {
			b2l_mb_log(mb, "msgbuf: answer to ioctl %u (transaction %u) that nobody waits for\n", b2l_mb_get32(m + 16),
			    b2l_mb_get16(m + 14));
		}
		(void)b2l_mb_post_ctl(mb, MB_IOCTL_RESP_POST, id, mb->off_resp + (id - B2L_MB_ID_RESP) * B2L_MB_CTL_BYTES);
		break;
	case MB_EVENT:
		len = b2l_mb_get16(m + 12);
		if (id < B2L_MB_ID_EVENT || id >= B2L_MB_ID_EVENT + B2L_MB_EVENT_BUFS) {
			mb->stats.unknown++;
			break;
		}
		mb->stats.events++;
		if (len <= B2L_MB_CTL_BYTES - mb->rx_offset && mb->on_event != NULL) {
			mb->dma->get(mb->dma->ctx, mb->off_event + (id - B2L_MB_ID_EVENT) * B2L_MB_CTL_BYTES + mb->rx_offset, mb->work, len);
			mb->on_event(mb->up_ctx, mb->work, len);
		}
		(void)b2l_mb_post_ctl(mb, MB_EVENT_POST, id, mb->off_event + (id - B2L_MB_ID_EVENT) * B2L_MB_CTL_BYTES);
		break;
	case MB_FLOW_CREATE_CPL:
	case MB_FLOW_DELETE_CPL:
		mb->flow_status = status;
		mb->flow_done = true;
		break;
	case MB_GEN_STATUS:
	case MB_RING_STATUS:
		b2l_mb_log(mb, "msgbuf: firmware reports %s status %d for ring %u, write index %u\n", m[0] == MB_GEN_STATUS ? "general" : "ring",
		    status, b2l_mb_get16(m + 10), b2l_mb_get16(m + 12));
		break;
	case MB_D2H_MAILBOX_DATA:
		len = b2l_mb_get32(m + 12);
		b2l_mb_log(mb, "msgbuf: firmware mailbox data 0x%08x%s\n", len, (len & MB_D2H_FWHALT) ? ": FIRMWARE HALTED" : "");
		if (len & MB_D2H_FWHALT) {
			mb->dead = "the firmware halted";
		}
		break;
	default:
		if (mb->stats.unknown++ < 8) {
			b2l_mb_log(mb, "msgbuf: control message type 0x%02x not known\n", m[0]);
		}
	}
}

static inline void
b2l_mb_tx_item(struct b2l_mb *mb, const uint8_t *m)
{
	uint32_t slot = b2l_mb_get32(m + 4) - 1;

	if (m[0] != MB_TX_STATUS || slot >= B2L_MB_TX_SLOTS || !mb->tx_busy[slot]) {
		mb->stats.unknown++;
		return;
	}
	mb->tx_busy[slot] = 0;
	mb->stats.tx_done++;
	if (b2l_mb_get16(m + 8) != 0 || b2l_mb_get16(m + 14) != 0) {
		mb->stats.tx_failed++;
	}
}

static inline void
b2l_mb_rx_item(struct b2l_mb *mb, const uint8_t *m)
{
	uint32_t slot = b2l_mb_get32(m + 4) - 1, len = b2l_mb_get16(m + 14), offset = b2l_mb_get16(m + 16);

	if (m[0] != MB_RX_CPL || slot >= mb->rx_bufs) {
		mb->stats.unknown++;
		return;
	}
	if (offset == 0) {
		offset = mb->rx_offset;
	}
	if ((b2l_mb_get16(m + 18) & 0x7) == 0x1 && len >= 14 && offset <= B2L_MB_PKT_BYTES && len <= B2L_MB_PKT_BYTES - offset) {
		mb->stats.rx++;
		if (mb->on_rx != NULL) {
			mb->dma->get(mb->dma->ctx, mb->off_rx + slot * B2L_MB_PKT_BYTES + offset, mb->work, len);
			mb->on_rx(mb->up_ctx, mb->work, len);
		}
	} else {
		mb->stats.rx_bad++;
	}
	(void)b2l_mb_post_rx(mb, slot);
}

static inline void
b2l_mb_d2h(struct b2l_mb *mb, unsigned which)
{
	struct b2l_mb_ring *ring = &mb->ring[which];
	uint8_t item[40];
	uint16_t w = b2l_mb_idx_rd(mb, ring->w_addr);
	unsigned budget = ring->depth;

	if (w >= ring->depth) {
		b2l_mb_log(mb, "msgbuf: ring %u write index %u is outside the ring of %u\n", which, w, ring->depth);
		mb->dead = "the firmware wrote a ring index outside its ring";
		return;
	}
	if (w == ring->r) {
		return;
	}
	while (ring->r != w && budget-- && mb->dead == NULL) {
		mb->dma->get(mb->dma->ctx, ring->base + ring->r * ring->item, item, ring->item);
		ring->r = (uint16_t)((ring->r + 1) % ring->depth);
		if (which == B2L_MB_CTRL_CPL) {
			b2l_mb_ctrl_item(mb, item);
		} else if (which == B2L_MB_TX_CPL) {
			b2l_mb_tx_item(mb, item);
		} else {
			b2l_mb_rx_item(mb, item);
		}
	}
	b2l_mb_idx_wr(mb, ring->r_addr, ring->r);
}

/* One look at everything the firmware may have for us. Every millisecond. */
static inline void
b2l_mb_poll(struct b2l_mb *mb)
{
	/* Not from inside an upcall: the ring loops below are not re-entrant. */
	if (!mb->up || mb->in_poll || mb->dead != NULL || !b2l_mb_link(mb)) {
		return;
	}
	mb->in_poll = true;
	mb->stats.polls++;
	uint32_t pending = b2l_mb_reg_rd(mb, mb->reg_int);
	if (pending == 0xffffffffu) {
		b2l_mb_log(mb, "msgbuf: the PCIe core's interrupt register reads all ones; the chip is gone\n");
		mb->dead = "the chip stopped answering";
		mb->in_poll = false;
		return;
	}
	if (pending != 0) {
		b2l_mb_reg_wr(mb, mb->reg_int, pending);
	}
	b2l_mb_d2h(mb, B2L_MB_CTRL_CPL);
	b2l_mb_d2h(mb, B2L_MB_TX_CPL);
	b2l_mb_d2h(mb, B2L_MB_RX_CPL);
	if ((mb->stats.polls & 0x1ff) == 0 && mb->dead == NULL && mb->d2h_mb_addr != 0) {
		uint32_t data = b2l_mb_tcm_rd(mb, mb->d2h_mb_addr);
		if (data & MB_D2H_FWHALT) {
			b2l_mb_log(mb, "msgbuf: firmware mailbox word 0x%08x: FIRMWARE HALTED\n", data);
			mb->dead = "the firmware halted";
		}
	}
	b2l_mb_h2d_commit(mb);
	mb->in_poll = false;
}

/* Poll for up to `ms` while *flag is false. */
static inline bool
b2l_mb_wait(struct b2l_mb *mb, const bool *flag, uint32_t ms)
{
	for (uint32_t t = 0; !*flag && t < ms && mb->dead == NULL; t++) {
		mb->hw->delay_us(mb->hw->ctx, 1000);
		b2l_mb_poll(mb);
	}
	return *flag;
}

/* ---- ioctl ------------------------------------------------------------------ */

#define B2L_MB_E_DEAD     (-1001)
#define B2L_MB_E_FULL     (-1002)
#define B2L_MB_E_TIMEOUT  (-1003)
#define B2L_MB_E_ARG      (-1004)

/* One firmware command: `in` bytes of buf go out, at most `cap` come back
 * into buf. 0 with the firmware's own status in *fwerr (0 or a negative
 * BCME code), or one of the B2L_MB_E_ codes. */
static inline int
b2l_mb_ioctl(struct b2l_mb *mb, uint32_t cmd, uint8_t *buf, uint32_t in, uint32_t cap, int *fwerr)
{
	uint8_t m[40] = { 0 };

	*fwerr = 0;
	if (!mb->up || mb->dead != NULL || !b2l_mb_link(mb)) {
		return B2L_MB_E_DEAD;
	}
	if (in > B2L_MB_CTL_BYTES || cap > B2L_MB_CTL_BYTES || (buf == NULL && (in || cap))) {
		return B2L_MB_E_ARG;
	}
	uint32_t len = in > cap ? in : cap;
	mb->dma->zero(mb->dma->ctx, mb->off_ioctl, (len + 3) & ~3u);
	if (in) {
		mb->dma->put(mb->dma->ctx, mb->off_ioctl, buf, in);
	}
	mb->trans++;
	m[0] = MB_IOCTL_REQ;
	b2l_mb_put32(m + 4, B2L_MB_ID_IOCTL_REQ);
	b2l_mb_put32(m + 8, cmd);
	b2l_mb_put16(m + 12, mb->trans);
	b2l_mb_put16(m + 14, len);       /* bytes of the request buffer that count */
	b2l_mb_put16(m + 16, len);       /* room for the answer */
	b2l_mb_put64(m + 24, b2l_mb_pa(mb, mb->off_ioctl));
	mb->ioctl_wait = true;
	mb->ioctl_done = false;
	mb->ioctl_out = buf;
	mb->ioctl_cap = cap;
	mb->ioctl_len = 0;
	if (!b2l_mb_h2d_put(mb, &mb->ring[B2L_MB_CTRL_SUB], m)) {
		mb->ioctl_wait = false;
		return mb->dead ? B2L_MB_E_DEAD : B2L_MB_E_FULL;
	}
	b2l_mb_h2d_commit(mb);
	mb->stats.ioctls++;
	bool done = b2l_mb_wait(mb, &mb->ioctl_done, B2L_MB_IOCTL_MS);
	mb->ioctl_wait = false;
	mb->ioctl_out = NULL;
	if (!done) {
		return mb->dead ? B2L_MB_E_DEAD : B2L_MB_E_TIMEOUT;
	}
	*fwerr = mb->ioctl_status;
	return 0;
}

/* ---- the flow ring and transmit ---------------------------------------------- */

static inline int
b2l_mb_flow_message(struct b2l_mb *mb, const uint8_t *m, const char *what)
{
	mb->flow_wait = true;
	mb->flow_done = false;
	if (!b2l_mb_link(mb)) {
		return B2L_MB_E_DEAD;
	}
	if (!b2l_mb_h2d_put(mb, &mb->ring[B2L_MB_CTRL_SUB], m)) {
		return mb->dead ? B2L_MB_E_DEAD : B2L_MB_E_FULL;
	}
	b2l_mb_h2d_commit(mb);
	if (!b2l_mb_wait(mb, &mb->flow_done, 1000)) {
		b2l_mb_log(mb, "msgbuf: no answer to flow ring %s\n", what);
		return mb->dead ? B2L_MB_E_DEAD : B2L_MB_E_TIMEOUT;
	}
	if (mb->flow_status != 0) {
		b2l_mb_log(mb, "msgbuf: flow ring %s refused, status %d\n", what, mb->flow_status);
	}
	return mb->flow_status;
}

/* One ring for all frames of the station interface (priority 0), named by
 * the first frame's addresses as brcmfmac does. */
static inline int
b2l_mb_flow_open(struct b2l_mb *mb, const uint8_t da[6], const uint8_t sa[6])
{
	uint8_t m[40] = { 0 };

	if (!mb->up || mb->dead != NULL || !b2l_mb_link(mb)) {
		return B2L_MB_E_DEAD;
	}
	if (mb->flow_open) {
		return 0;
	}
	mb->dma->zero(mb->dma->ctx, mb->off_flow, B2L_MB_FLOW_DEPTH * B2L_MB_FLOW_ITEM);
	mb->flow.base = mb->off_flow;
	mb->flow.depth = B2L_MB_FLOW_DEPTH;
	mb->flow.item = B2L_MB_FLOW_ITEM;
	mb->flow.w_addr = mb->h2d_w + B2L_MB_FLOW_RING_ID * mb->stride;
	mb->flow.r_addr = mb->h2d_r + B2L_MB_FLOW_RING_ID * mb->stride;
	mb->flow.w = mb->flow.r = 0;
	mb->flow.dirty = false;
	b2l_mb_idx_wr(mb, mb->flow.w_addr, 0);
	for (unsigned i = 0; i < B2L_MB_TX_SLOTS; i++) {
		mb->tx_busy[i] = 0;
	}
	m[0] = MB_FLOW_CREATE;
	for (unsigned i = 0; i < 6; i++) {
		m[8 + i] = da[i];
		m[14 + i] = sa[i];
	}
	b2l_mb_put16(m + 22, B2L_MB_FLOW_RING_ID);
	b2l_mb_put16(m + 28, B2L_MB_FLOW_DEPTH);
	b2l_mb_put16(m + 30, B2L_MB_FLOW_ITEM);
	b2l_mb_put64(m + 32, b2l_mb_pa(mb, mb->off_flow));
	int error = b2l_mb_flow_message(mb, m, "create");
	mb->flow_open = error == 0;
	return error;
}

static inline void
b2l_mb_flow_close(struct b2l_mb *mb)
{
	uint8_t m[40] = { 0 };

	if (!mb->flow_open) {
		return;
	}
	mb->flow_open = false;
	if (!mb->up || mb->dead != NULL) {
		return;
	}
	m[0] = MB_FLOW_DELETE;
	b2l_mb_put16(m + 8, B2L_MB_FLOW_RING_ID);
	(void)b2l_mb_flow_message(mb, m, "delete");
}

/* One Ethernet frame. 0, or a B2L_MB_E_ code (the frame is dropped). */
static inline int
b2l_mb_tx(struct b2l_mb *mb, const uint8_t *frame, uint32_t len)
{
	uint8_t m[48] = { 0 };
	uint32_t slot = B2L_MB_TX_SLOTS;

	if (!mb->up || mb->dead != NULL || !mb->flow_open || (!mb->in_poll && !b2l_mb_link(mb))) {
		return B2L_MB_E_DEAD;
	}
	if (len < 14 || len > B2L_MB_PKT_BYTES) {
		return B2L_MB_E_ARG;
	}
	for (unsigned i = 0; i < B2L_MB_TX_SLOTS && slot == B2L_MB_TX_SLOTS; i++) {
		unsigned at = (mb->tx_next + i) % B2L_MB_TX_SLOTS;
		if (!mb->tx_busy[at]) {
			slot = at;
		}
	}
	if (slot == B2L_MB_TX_SLOTS || !b2l_mb_h2d_room(mb, &mb->flow)) {
		mb->stats.tx_dropped++;
		return B2L_MB_E_FULL;
	}
	mb->tx_next = slot + 1;
	/* The Ethernet header travels in the message, the rest in the buffer. */
	mb->dma->put(mb->dma->ctx, mb->off_tx + slot * B2L_MB_PKT_BYTES, frame + 14, len - 14);
	m[0] = MB_TX_POST;
	b2l_mb_put32(m + 4, slot + 1);
	for (unsigned i = 0; i < 14; i++) {
		m[8 + i] = frame[i];
	}
	m[22] = 0x01;                    /* an 802.3 frame, priority 0 */
	m[23] = 1;                       /* one segment */
	b2l_mb_put64(m + 32, b2l_mb_pa(mb, mb->off_tx + slot * B2L_MB_PKT_BYTES));
	b2l_mb_put16(m + 42, len - 14);
	mb->tx_busy[slot] = 1;
	(void)b2l_mb_h2d_put(mb, &mb->flow, m);
	b2l_mb_h2d_commit(mb);
	mb->stats.tx++;
	return 0;
}

/* ---- start ------------------------------------------------------------------ */

static inline uint32_t
b2l_mb_carve(uint32_t *at, uint32_t bytes)
{
	uint32_t off = *at;

	*at = (off + bytes + 63) & ~63u;
	return off;
}

/* r: the result of the stage-5 run that left the firmware running. */
static inline const char *
b2l_mb_start(struct b2l_mb *mb, const struct b2l_pcie_io *hw, const struct b2l_dma *dma, const struct b2l_pcie_result *r)
{
	/* bcmdhd's depths for this chip; item sizes of IPC 7 and of 6. */
	static const uint16_t depth[B2L_MB_RINGS] = { 64, 512, 64, 1024, 512 };
	static const uint8_t item7[B2L_MB_RINGS] = { 40, 32, 24, 24, 40 }, item6[B2L_MB_RINGS] = { 40, 32, 24, 16, 32 };
	void *up_ctx = mb->up_ctx;
	void (*on_event)(void *, const uint8_t *, uint32_t) = mb->on_event;
	void (*on_rx)(void *, const uint8_t *, uint32_t) = mb->on_rx;

	__builtin_memset(mb, 0, sizeof(*mb));
	mb->up_ctx = up_ctx;
	mb->on_event = on_event;
	mb->on_rx = on_rx;
	mb->hw = hw;
	mb->dma = dma;
	mb->shared = r->shared;
	mb->flags = r->shared_flags;
	mb->version = (uint8_t)r->shared_flags;
	mb->ram_base = r->ram_base;
	mb->ram_size = r->ram_size;
	mb->pcie2_base = r->pcie2_base;
	mb->pcie2_rev = r->pcie2_rev;
	if (!r->link_left_up || r->shared == 0 || r->pcie2_base == 0 || hw->rd16 == NULL || hw->wr16 == NULL) {
		return "the firmware is not running (stage 5 first)";
	}
	if (mb->version < 6 || mb->version > 7) {
		return "only IPC versions 6 and 7 are spoken";
	}
	if (dma == NULL || dma->bytes < B2L_MB_DMA_BYTES || (dma->pa & 0xfff)) {
		return "no DMA memory";
	}
	if (!b2l_mb_link(mb)) {
		return "the PCIe link is down";
	}
	bool wide = mb->pcie2_rev >= 64;
	mb->reg_int = wide ? MB_REG64_MAILBOXINT : MB_REG_MAILBOXINT;
	mb->reg_mask = wide ? MB_REG64_MAILBOXMASK : MB_REG_MAILBOXMASK;
	mb->reg_db0 = wide ? MB_REG64_H2D_DB0 : MB_REG_H2D_DB0;
	mb->reg_db1 = wide ? MB_REG64_H2D_DB1 : MB_REG_H2D_DB1;

	/* What the firmware says about itself. */
	uint32_t shared = mb->shared, flags = b2l_mb_tcm_rd(mb, shared);
	if (flags != mb->flags) {
		b2l_mb_log(mb, "msgbuf: shared structure flags read 0x%08x, were 0x%08x: the firmware restarted or halted\n", flags, mb->flags);
		return "the shared structure changed";
	}
	mb->rx_bufs = b2l_mb_tcm_rd(mb, shared + BRCM_SHARED_RXBUFPOST) >> 16;
	if (mb->rx_bufs == 0) {
		mb->rx_bufs = 255;
	}
	if (mb->rx_bufs > B2L_MB_RX_MAX) {
		mb->rx_bufs = B2L_MB_RX_MAX;
	}
	mb->rx_offset = b2l_mb_tcm_rd(mb, shared + BRCM_SHARED_RX_DATAOFFSET);
	mb->d2h_mb_addr = b2l_mb_tcm_rd(mb, shared + BRCM_SHARED_D2H_MAILBOX);
	mb->ring_info = b2l_mb_tcm_rd(mb, shared + BRCM_SHARED_RING_INFO);
	if (!b2l_mb_in_ram(mb, mb->d2h_mb_addr, 4)) {
		mb->d2h_mb_addr = 0;
	}
	if (mb->rx_offset > 256 || !b2l_mb_in_ram(mb, mb->ring_info, 60) || (mb->ring_info & 3)) {
		b2l_mb_log(mb, "msgbuf: rx data offset %u, ring info 0x%08x: not usable\n", mb->rx_offset, mb->ring_info);
		return "the shared structure does not describe rings";
	}
	uint32_t info = mb->ring_info, ringmem = b2l_mb_tcm_rd(mb, info), d2h_w = b2l_mb_tcm_rd(mb, info + 12), d2h_r = b2l_mb_tcm_rd(mb, info + 16);
	uint32_t counts = b2l_mb_tcm_rd(mb, info + 52), max_cpl = b2l_mb_tcm_rd(mb, info + 56) & 0xffff;
	mb->h2d_w = b2l_mb_tcm_rd(mb, info + 4);
	mb->h2d_r = b2l_mb_tcm_rd(mb, info + 8);
	mb->max_flow = counts & 0xffff;
	mb->stride = (mb->flags & MB_FLAG_2BYTE_INDEX) ? 2 : 4;
	b2l_mb_log(mb, "msgbuf: ring info at 0x%x: ring memory 0x%x, indices h2d w 0x%x r 0x%x, d2h w 0x%x r 0x%x, stride %u; max %u flow, %u submit, %u complete rings\n",
	    info, ringmem, mb->h2d_w, mb->h2d_r, d2h_w, d2h_r, mb->stride, mb->max_flow, counts >> 16, max_cpl);
	if (mb->flags & MB_FLAG_DMA_INDEX) {
		b2l_mb_log(mb, "msgbuf: the firmware offers indices in host memory; the ones in its RAM are used\n");
	}
	uint32_t span = (B2L_MB_FLOW_RING_ID + 1) * mb->stride;
	if (!b2l_mb_in_ram(mb, ringmem, B2L_MB_RINGS * 16) || !b2l_mb_in_ram(mb, mb->h2d_w, span) || !b2l_mb_in_ram(mb, mb->h2d_r, span) ||
	    !b2l_mb_in_ram(mb, d2h_w, 3 * mb->stride) || !b2l_mb_in_ram(mb, d2h_r, 3 * mb->stride) || mb->max_flow == 0 || mb->max_flow > 512) {
		return "the ring info points outside the chip's RAM";
	}

	/* Our side of the memory. */
	uint32_t at = 0;
	mb->dma->zero(mb->dma->ctx, 0, dma->bytes);
	for (unsigned i = 0; i < B2L_MB_RINGS; i++) {
		struct b2l_mb_ring *ring = &mb->ring[i];
		bool h2d = i < B2L_MB_CTRL_CPL;
		ring->depth = depth[i];
		ring->item = mb->version >= 7 ? item7[i] : item6[i];
		ring->base = b2l_mb_carve(&at, ring->depth * ring->item);
		ring->w_addr = (h2d ? mb->h2d_w : d2h_w) + (h2d ? i : i - B2L_MB_CTRL_CPL) * mb->stride;
		ring->r_addr = (h2d ? mb->h2d_r : d2h_r) + (h2d ? i : i - B2L_MB_CTRL_CPL) * mb->stride;
	}
	mb->off_flow = b2l_mb_carve(&at, B2L_MB_FLOW_DEPTH * B2L_MB_FLOW_ITEM);
	mb->off_scratch = b2l_mb_carve(&at, 8);
	mb->off_trap = b2l_mb_carve(&at, B2L_MB_TRAP_BYTES);
	mb->off_ioctl = b2l_mb_carve(&at, B2L_MB_CTL_BYTES);
	mb->off_resp = b2l_mb_carve(&at, B2L_MB_RESP_BUFS * B2L_MB_CTL_BYTES);
	mb->off_event = b2l_mb_carve(&at, B2L_MB_EVENT_BUFS * B2L_MB_CTL_BYTES);
	mb->off_tx = b2l_mb_carve(&at, B2L_MB_TX_SLOTS * B2L_MB_PKT_BYTES);
	mb->off_rx = b2l_mb_carve(&at, mb->rx_bufs * B2L_MB_PKT_BYTES);
	if (at > dma->bytes) {
		return "the DMA region is too small";
	}

	/* The host's capabilities, as bcmdhd announces them for this chip (the
	 * firmware delivers no tx or rx completions without), with a buffer
	 * for the firmware's trap record. */
	uint32_t cap = mb->version | MB_HOSTCAP_DS_NO_OOB_DW | MB_HOSTCAP_UR_NO_TRAP | MB_HOSTCAP_EXT_TRAP;
	if (mb->flags & MB_FLAG_HOSTRDY_DB1) {
		cap |= MB_HOSTCAP_HOSTRDY;
	}
	b2l_mb_tcm_wr(mb, shared + MB_SHARED_TRAP_ADDR, (uint32_t)b2l_mb_pa(mb, mb->off_trap));
	b2l_mb_tcm_wr(mb, shared + MB_SHARED_TRAP_ADDR + 4, (uint32_t)(b2l_mb_pa(mb, mb->off_trap) >> 32));
	b2l_mb_tcm_wr(mb, shared + BRCM_SHARED_HOST_CAP, cap);

	/* Each ring's depth, item size and address into the firmware's table. */
	for (unsigned i = 0; i < B2L_MB_RINGS; i++) {
		uint32_t entry = ringmem + i * 16;
		b2l_mb_tcm_wr(mb, entry + 4, mb->ring[i].depth | mb->ring[i].item << 16);
		b2l_mb_tcm_wr(mb, entry + 8, (uint32_t)b2l_mb_pa(mb, mb->ring[i].base));
		b2l_mb_tcm_wr(mb, entry + 12, (uint32_t)(b2l_mb_pa(mb, mb->ring[i].base) >> 32));
	}
	b2l_mb_tcm_wr(mb, shared + MB_SHARED_SCRATCH_ADDR, (uint32_t)b2l_mb_pa(mb, mb->off_scratch));
	b2l_mb_tcm_wr(mb, shared + MB_SHARED_SCRATCH_ADDR + 4, (uint32_t)(b2l_mb_pa(mb, mb->off_scratch) >> 32));
	b2l_mb_tcm_wr(mb, shared + MB_SHARED_SCRATCH_LEN, 8);
	b2l_mb_log(mb, "msgbuf: host capabilities 0x%08x; five rings and %u KiB of buffers at bus address 0x%llx; %u rx buffers, rx data offset %u\n",
	    cap, at >> 10, (unsigned long long)dma->pa, mb->rx_bufs, mb->rx_offset);

	/* BAR0 on the PCIe core from now on; no interrupt source enabled. */
	hw->wr(hw->ctx, B2L_PCIE_CFG, BRCM_CFG_BAR0_WINDOW, mb->pcie2_base);
	if (hw->rd(hw->ctx, B2L_PCIE_CFG, BRCM_CFG_BAR0_WINDOW) != mb->pcie2_base) {
		return "the BAR0 window register did not take the PCIe core";
	}
	b2l_mb_reg_wr(mb, mb->reg_mask, 0);
	uint32_t pending = b2l_mb_reg_rd(mb, mb->reg_int);
	if (pending == 0xffffffffu) {
		return "the PCIe core's registers read all ones";
	}
	b2l_mb_reg_wr(mb, mb->reg_int, pending);

	/* Empty buffers: ioctl answers, events, received frames. */
	mb->up = true;
	bool ok = true;
	for (unsigned i = 0; i < B2L_MB_RESP_BUFS; i++) {
		ok = b2l_mb_post_ctl(mb, MB_IOCTL_RESP_POST, B2L_MB_ID_RESP + i, mb->off_resp + i * B2L_MB_CTL_BYTES) && ok;
	}
	for (unsigned i = 0; i < B2L_MB_EVENT_BUFS; i++) {
		ok = b2l_mb_post_ctl(mb, MB_EVENT_POST, B2L_MB_ID_EVENT + i, mb->off_event + i * B2L_MB_CTL_BYTES) && ok;
	}
	for (unsigned i = 0; i < mb->rx_bufs; i++) {
		ok = b2l_mb_post_rx(mb, i) && ok;
	}
	if (!ok) {
		mb->up = false;
		return "the submit rings did not take the first buffers";
	}
	b2l_mb_h2d_commit(mb);
	/* Host ready, then the first doorbell once more: the firmware looks at
	 * the submit rings again only after it. */
	if (mb->flags & MB_FLAG_HOSTRDY_DB1) {
		b2l_mb_reg_wr(mb, mb->reg_db1, 1);
	}
	b2l_mb_reg_wr(mb, mb->reg_db0, 1);
	b2l_mb_log(mb, "msgbuf: %u + %u + %u buffers posted, host-ready%s and doorbell written (interrupt status was 0x%x)\n", B2L_MB_RESP_BUFS,
	    B2L_MB_EVENT_BUFS, mb->rx_bufs, (mb->flags & MB_FLAG_HOSTRDY_DB1) ? "" : " not asked for", pending);
	return NULL;
}

/* The last `max` bytes the firmware printed on its console (a ring in its
 * RAM). Read-only and bounded; works whether or not the rings do. */
static inline void
b2l_mb_console(struct b2l_mb *mb, uint32_t max)
{
	if (mb->shared == 0 || mb->hw == NULL || !b2l_mb_link(mb)) {
		return;
	}
	uint32_t console = b2l_mb_tcm_rd(mb, mb->shared + BRCM_SHARED_CONSOLE);
	if (!b2l_mb_in_ram(mb, console, 20) || (console & 3)) {
		b2l_mb_log(mb, "firmware console: pointer 0x%08x is outside the RAM\n", console);
		return;
	}
	uint32_t buf = b2l_mb_tcm_rd(mb, console + 8), size = b2l_mb_tcm_rd(mb, console + 12), end = b2l_mb_tcm_rd(mb, console + 16);
	if (size == 0 || size > 0x40000 || (buf & 3) || !b2l_mb_in_ram(mb, buf, (size + 3) & ~3u) || end > size) {
		b2l_mb_log(mb, "firmware console: buffer 0x%08x size 0x%x index 0x%x not usable\n", buf, size, end);
		return;
	}
	if (max > size) {
		max = size;
	}
	b2l_mb_log(mb, "firmware console: write index %u of %u; the last %u bytes:\n", end, size, max);
	char line[160];
	unsigned n = 0;
	for (uint32_t i = 0; i < max; i++) {
		uint32_t at = (end + size - max + i) % size;
		char c = (char)(b2l_mb_tcm_rd(mb, buf + (at & ~3u)) >> (8 * (at & 3)));
		if (c == '\r' || c == 0) {
			continue;
		}
		if (c != '\n') {
			line[n++] = c >= 0x20 && c < 0x7f ? c : '.';
		}
		if (c == '\n' || n == sizeof(line) - 1) {
			line[n] = 0;
			if (n) {
				b2l_mb_log(mb, "fw: %s\n", line);
			}
			n = 0;
		}
	}
	if (n) {
		line[n] = 0;
		b2l_mb_log(mb, "fw: %s\n", line);
	}
}

/* For a failed command: where the rings stand, on both sides. */
static inline void
b2l_mb_dump(struct b2l_mb *mb, const char *why)
{
	static const char *const names[B2L_MB_RINGS] = { "ctrl-submit", "rx-post", "ctrl-complete", "tx-complete", "rx-complete" };

	if (!mb->up || !b2l_mb_link(mb)) {
		return;
	}
	b2l_mb_log(mb, "msgbuf: %s: interrupt status 0x%x, firmware mailbox 0x%x, flags now 0x%08x\n", why, b2l_mb_reg_rd(mb, mb->reg_int),
	    mb->d2h_mb_addr ? b2l_mb_tcm_rd(mb, mb->d2h_mb_addr) : 0, b2l_mb_tcm_rd(mb, mb->shared));
	for (unsigned i = 0; i < B2L_MB_RINGS; i++) {
		b2l_mb_log(mb, "msgbuf: ring %s: ours w %u r %u; in the chip w %u r %u\n", names[i], mb->ring[i].w, mb->ring[i].r,
		    b2l_mb_idx_rd(mb, mb->ring[i].w_addr), b2l_mb_idx_rd(mb, mb->ring[i].r_addr));
	}
	b2l_mb_log(mb, "msgbuf: %u polls, %u ioctls, %u events, rx %u (+%u bad), tx %u done %u failed %u dropped %u, unknown %u\n", mb->stats.polls,
	    mb->stats.ioctls, mb->stats.events, mb->stats.rx, mb->stats.rx_bad, mb->stats.tx, mb->stats.tx_done, mb->stats.tx_failed,
	    mb->stats.tx_dropped, mb->stats.unknown);
}
#endif
