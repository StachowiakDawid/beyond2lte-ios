/* SPDX-License-Identifier: BSD-2-Clause */
/* The real SD data path (b2l_sd_protocol.h) against a model of the DesignWare
 * host and a block-addressed card. The model is synthetic: no register dump,
 * card identity or sector content comes from a device. It encodes the
 * controller behaviour the data path relies on, so it shows that the code is
 * consistent with those assumptions, not that the hardware agrees.
 *
 * The IDMAC part of the model reads its descriptors from, and moves data
 * to and from, a "memory" that the CPU only reaches through a write-back
 * cache with 64-byte lines and no coherency: lines the CPU changed reach the
 * memory only when cleaned (a whole dirty line at a time), and the CPU sees
 * what the engine wrote only after an invalidate.
 *
 * FIFO thresholds, as the DesignWare databook describes them and as Linux's
 * dw_mmc relies on them: the engine takes a burst of MSIZE items out of the
 * FIFO while it holds more than RX_WMark, and flushes what is left once the
 * card has sent everything. With the card read threshold on, the card sends
 * a block only when the FIFO has room for the threshold; a FIFO that never
 * gets that room ends in a host timeout. The model's FIFO is one 512-byte
 * block of 8-byte items, like the phone's. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "b2l_sd_transport.h"
#include "b2l_sd_protocol.h"

#define BLOCKS 512U
enum { IDLE_TRAN, SENDING, RECEIVING, STANDBY };
static struct model {
    uint32_t reg[0x100];        /* registers below 0x400, by offset / 4 */
    unsigned char image[BLOCKS * 512];
    unsigned item;              /* FIFO item bytes: 8 or 4 */
    int state;
    uint32_t sticky;            /* card status error bits, cleared when read */
    uint32_t lba, total, moved, arrived, level; /* items */
    int auto_stop, half_word;
    unsigned busy;              /* status reads the card stays busy */
    unsigned busy_after_write;
    unsigned settling;          /* status reads that still show the programming state */
    /* Faults. */
    int trickle, gone, stuck_busy, short_data;
    unsigned crc_at;            /* raise DCRC once this many items have moved */
    unsigned crc_times, hle_times, program_error_times, reset_stuck;
    /* Observations. */
    unsigned commands, stops, status_queries, fifo_resets, ctrl_resets, clock_updates;
    uint64_t now;
    int phase;
    /* IDMAC. */
    uint64_t dbaddr, desc;      /* ring base, descriptor in use */
    uint32_t desc_offset, idsts, chained;
    int dma_cmd, engine_done, poll_demanded;
    unsigned dma_resets, idmac_resets, dma_commands;
    /* DMA faults: fatal bus error after this many items; RI/TI never latched. */
    unsigned fbe_at, fbe_times;
    int no_status_latch;
    uint32_t inherited_thld;
    int reset_clears_thld;
    /* FIFO thresholds. */
    uint32_t grant;             /* items left of the burst the engine was granted */
    unsigned stalled;           /* ticks the read threshold has held the card back */
    int fifoth_drop;            /* FIFOTH writes ignored: 1 Linux's value, 2 all */
    uint32_t fifoth_at_command, thld_at_command;
} m;
#define FIRMWARE_FIFOTH 0x201f0020U /* bursts of 8, RX_WMark 31, TX_WMark 32 */
#define LINUX_FIFOTH 0x401f0020U    /* bursts of 32, RX_WMark 31, TX_WMark 32 */
#define STALL_TICKS 40U
static uint32_t read_end(void) { return m.short_data ? m.total / 2 : m.total; }

/* ---- Memory behind a non-coherent write-back cache ---------------------- */
#define ARENA (4096U + 131072U)
#define ARENA_PA 0x880000000ULL
#define LINE 64U
static _Alignas(4096) unsigned char cpu[ARENA];   /* what the CPU reads and writes */
static unsigned char dram[ARENA], synced[ARENA]; /* memory; cpu as last synced */
static unsigned cleans, flushes;
static size_t arena_index(const void *va) { size_t i = (size_t)((const unsigned char *)va - cpu); assert(i < ARENA); return i; }
static size_t pa_index(uint64_t pa) { assert(pa >= ARENA_PA && pa - ARENA_PA < ARENA); return (size_t)(pa - ARENA_PA); }
static void cache_range(const void *va, size_t bytes, size_t *first, size_t *end)
{
    *first = arena_index(va) / LINE * LINE;
    *end = (arena_index(va) + bytes + LINE - 1) / LINE * LINE;
    assert(*end <= ARENA);
}
/* Write back lines that differ from their last synced state. */
static void write_back(size_t first, size_t end)
{
    for (size_t line = first; line < end; line += LINE)
        if (memcmp(cpu + line, synced + line, LINE)) {
            memcpy(dram + line, cpu + line, LINE);
            memcpy(synced + line, cpu + line, LINE);
        }
}
/* The data path cleans only what it has just stored (the descriptors it
 * built, the data it copied in), and a store dirties a line even when it
 * writes the value the line already held, so every line of the range goes
 * back to memory. */
static void mock_clean(void *context, void *va, size_t bytes)
{
    size_t first, end;
    (void)context; cleans++;
    cache_range(va, bytes, &first, &end);
    memcpy(dram + first, cpu + first, end - first);
    memcpy(synced + first, cpu + first, end - first);
}
/* Clean (only lines changed since they were last synced) and invalidate. */
static void mock_flush(void *context, void *va, size_t bytes)
{
    size_t first, end;
    (void)context; flushes++;
    cache_range(va, bytes, &first, &end);
    write_back(first, end);
    memcpy(cpu + first, dram + first, end - first);
    memcpy(synced + first, dram + first, end - first);
}
static void mock_no_op(void *context, void *va, size_t bytes) { (void)context; (void)va; (void)bytes; }
static void dram_read(uint64_t pa, void *out, size_t n) { size_t i = pa_index(pa); assert(i + n <= ARENA); memcpy(out, dram + i, n); }
static void dram_write(uint64_t pa, const void *in, size_t n) { size_t i = pa_index(pa); assert(i + n <= ARENA); memcpy(dram + i, in, n); }

static uint32_t card_status(void)
{
    uint32_t state = m.state == IDLE_TRAN ? 4 : m.state == SENDING ? 5 : m.state == RECEIVING ? 6 : 3;
    uint32_t r1 = m.sticky | state << 9 | (m.state == IDLE_TRAN ? B2L_SD_R1_READY : 0);
    if (m.state == IDLE_TRAN && m.settling) { m.settling--; r1 = m.sticky | 7U << 9; }
    m.sticky = 0;
    return r1;
}

static void data_done(void)
{
    m.reg[B2L_SD_RINTSTS / 4] |= B2L_SD_INT_DTO | (m.auto_stop ? B2L_SD_INT_ACD : 0);
    if (m.state == RECEIVING) {
        m.busy = m.busy_after_write;
        if (m.program_error_times) { m.program_error_times--; m.sticky |= 1U << 19; }
    }
    if (m.auto_stop || m.total * m.item == 512) m.state = IDLE_TRAN;
}

/* ---- IDMAC ---------------------------------------------------------------- */
static int engine_on(void)
{
    uint32_t both = B2L_SD_CTRL_IDMAC | B2L_SD_CTRL_DMA_ENABLE;
    return (m.reg[B2L_SD_CTRL / 4] & both) == both && (m.reg[B2L_SD_BMOD / 4] & B2L_SD_BMOD_ENABLE);
}

/* The descriptor in use, as memory holds it; 0 when the CPU has not handed
 * it over (descriptor unavailable: the engine waits). */
static int engine_desc(struct b2l_sd_desc *d)
{
    uint32_t size;
    dram_read(m.desc, d, sizeof(*d));
    if (!(d->des0 & B2L_SD_DESC_OWN)) { m.idsts |= B2L_SD_IDSTS_DU | B2L_SD_IDSTS_AIS; return 0; }
    /* First-descriptor flag on the first one only. */
    assert(!!(d->des0 & B2L_SD_DESC_FD) == (m.chained == 0));
    size = d->des2 & 0x1fffU;
    assert(size && size <= B2L_SD_DESC_BYTES && size % m.item == 0 && !(d->des2 >> 13));
    return 1;
}

static void engine_close(struct b2l_sd_desc *d, int write)
{
    m.chained += d->des2 & 0x1fffU;
    d->des0 &= ~B2L_SD_DESC_OWN;
    dram_write(m.desc, &d->des0, 4);
    m.desc_offset = 0;
    if (d->des0 & B2L_SD_DESC_LD) {
        /* The chain covers exactly the byte count. */
        assert(m.chained == m.reg[B2L_SD_BYTCNT / 4] && !(d->des0 & B2L_SD_DESC_CH));
        m.engine_done = 1;
        if (!m.no_status_latch) m.idsts |= (write ? B2L_SD_IDSTS_TI : B2L_SD_IDSTS_RI) | B2L_SD_IDSTS_NIS;
    } else {
        assert((d->des0 & (B2L_SD_DESC_CH | B2L_SD_DESC_DIC)) == (B2L_SD_DESC_CH | B2L_SD_DESC_DIC));
        assert(m.chained < m.reg[B2L_SD_BYTCNT / 4]);
        m.desc = (uint64_t)d->next_hi << 32 | d->next_lo;
    }
}

/* Moves FIFO items between the FIFO and memory, as descriptors allow. */
static void engine_step(void)
{
    unsigned budget = m.trickle ? 3U : 1U << 30;
    if (!m.dma_cmd || m.engine_done || !engine_on()) return;
    while (budget--) {
        struct b2l_sd_desc d;
        int write = m.dma_cmd == 2;
        uint64_t pa;
        unsigned char *card;
        if (!write && !m.level) return;
        if (write && (m.moved == m.total || m.level == B2L_SD_FIFO_DEPTH)) return;
        if (!engine_desc(&d)) return;
        if (!write && !m.grant) {
            static const uint32_t bursts[] = { 1, 4, 8, 16, 32, 64, 128, 256 };
            uint32_t fifoth = m.reg[B2L_SD_FIFOTH / 4], burst = bursts[B2L_SD_FIFOTH_MSIZE(fifoth)];
            if (m.level > B2L_SD_FIFOTH_RX(fifoth)) m.grant = burst < m.level ? burst : m.level;
            else if (m.state != SENDING || m.arrived == read_end()) m.grant = m.level;
            else return;
        }
        if (!write) m.grant--;
        if (m.fbe_times && m.moved == m.fbe_at) {
            m.fbe_times--;
            m.idsts |= B2L_SD_IDSTS_FBE | B2L_SD_IDSTS_AIS;
            m.reg[B2L_SD_BMOD / 4] &= ~B2L_SD_BMOD_ENABLE;
            return;
        }
        pa = ((uint64_t)d.buffer_hi << 32 | d.buffer_lo) + m.desc_offset;
        card = m.image + m.lba * 512 + m.moved * m.item;
        if (write) { dram_read(pa, card, m.item); m.level++; }
        else { dram_write(pa, card, m.item); m.level--; }
        m.moved++; m.desc_offset += m.item;
        if (m.crc_times && m.moved == m.crc_at) { m.crc_times--; m.reg[B2L_SD_RINTSTS / 4] |= B2L_SD_INT_DCRC; }
        if (m.desc_offset == (d.des2 & 0x1fffU)) engine_close(&d, write);
    }
}

static void command(uint32_t cmd)
{
    uint32_t index = cmd & 63, arg = m.reg[B2L_SD_CMDARG / 4];
    uint32_t *raw = &m.reg[B2L_SD_RINTSTS / 4];
    if (cmd & B2L_SD_CMD_CLOCK_ONLY) { m.clock_updates++; return; }
    assert(cmd & B2L_SD_CMD_HOLD);
    m.commands++;
    if (m.hle_times) { m.hle_times--; *raw |= B2L_SD_INT_HLE; return; }
    /* Only a stop may be sent while data moves or the card is busy. */
    if (!(cmd & B2L_SD_CMD_STOP)) assert(!m.busy && (cmd & B2L_SD_CMD_WAIT_DATA));
    *raw |= B2L_SD_INT_CDONE;
    if (m.gone) { *raw |= B2L_SD_INT_RTO; return; }
    assert((cmd & B2L_SD_CMD_R1) == B2L_SD_CMD_R1);
    switch (index) {
    case 12:
        m.stops++;
        assert((cmd & B2L_SD_CMD_STOP) && !(cmd & B2L_SD_CMD_DATA));
        if (m.state == SENDING || m.state == RECEIVING) {
            m.reg[B2L_SD_RESP0 / 4] = card_status();
            if (m.state == RECEIVING) m.busy = 2;
            m.state = IDLE_TRAN;
        } else {
            m.sticky |= B2L_SD_R1_ILLEGAL;
            *raw |= B2L_SD_INT_RTO;
        }
        break;
    case 16:
        m.status_queries++;
        assert(arg == 512 && !(cmd & B2L_SD_CMD_DATA));
        if (m.state != IDLE_TRAN && m.state != STANDBY) { m.sticky |= B2L_SD_R1_ILLEGAL; *raw |= B2L_SD_INT_RTO; break; }
        m.reg[B2L_SD_RESP0 / 4] = card_status();
        break;
    case 17: case 18: case 24: case 25: {
        int write = index >= 24, multi = index == 18 || index == 25;
        uint32_t bytes = m.reg[B2L_SD_BYTCNT / 4];
        assert((cmd & B2L_SD_CMD_DATA) && !!(cmd & B2L_SD_CMD_WRITE) == write);
        assert(!!(cmd & B2L_SD_CMD_AUTO_STOP) == multi && m.reg[B2L_SD_BLKSIZ / 4] == 512);
        assert(bytes && bytes % 512 == 0 && (multi || bytes == 512) && !m.level);
        if (m.state != IDLE_TRAN) { m.sticky |= B2L_SD_R1_ILLEGAL; *raw |= B2L_SD_INT_RTO; break; }
        if (arg >= BLOCKS || bytes / 512 > BLOCKS - arg) {
            m.reg[B2L_SD_RESP0 / 4] = card_status() | 1U << 31;
            break;
        }
        m.reg[B2L_SD_RESP0 / 4] = card_status();
        m.state = write ? RECEIVING : SENDING;
        m.lba = arg; m.total = bytes / m.item; m.moved = m.arrived = m.level = 0;
        m.auto_stop = multi; m.half_word = 0; m.grant = 0; m.stalled = 0;
        m.fifoth_at_command = m.reg[B2L_SD_FIFOTH / 4]; m.thld_at_command = m.reg[B2L_SD_CDTHRCTL / 4];
        if (m.thld_at_command != m.inherited_thld)
            assert(!write && (m.reg[B2L_SD_CTRL / 4] & B2L_SD_CTRL_IDMAC));
        if (m.reg[B2L_SD_CTRL / 4] & B2L_SD_CTRL_IDMAC) {
            /* The engine is set up before the command, as Linux does, with
             * Linux's interrupt enables (the interrupt output itself off). */
            assert(engine_on() && m.poll_demanded && m.dbaddr);
            assert(m.reg[B2L_SD_IDINTEN / 4] == (B2L_SD_IDSTS_NIS | B2L_SD_IDSTS_RI | B2L_SD_IDSTS_TI));
            assert(!(m.reg[B2L_SD_CTRL / 4] & B2L_SD_CTRL_INT_ENABLE));
            m.dma_cmd = write ? 2 : 1; m.dma_commands++;
            m.desc = m.dbaddr; m.desc_offset = m.chained = 0; m.engine_done = 0;
        } else {
            assert(!(m.reg[B2L_SD_CTRL / 4] & B2L_SD_CTRL_DMA_ENABLE));
            m.dma_cmd = 0;
        }
        break;
    }
    default:
        assert(!"unexpected command index");
    }
}

/* Time passes on the bus between two polls of either status register. */
static void tick(void)
{
    engine_step();
    m.phase ^= 1;
    if (m.trickle && !m.phase) return;
    if (m.state == SENDING && m.arrived < m.total) {
        /* Data arrives a FIFO at a time at most. */
        uint32_t end = read_end(), thld = m.reg[B2L_SD_CDTHRCTL / 4];
        uint32_t n = end - m.arrived, room = B2L_SD_FIFO_DEPTH - m.level;
        if (m.trickle && n > 5) n = 5;
        if (n > room) n = room;
        if (thld & B2L_SD_CDTHRCTL_READ) {
            /* A block starts only with room for the threshold. */
            uint32_t block = 512 / m.item, at = m.arrived % block;
            assert((thld >> 16) / m.item <= B2L_SD_FIFO_DEPTH);
            if (!at && room < (thld >> 16) / m.item) {
                n = 0;
                if (++m.stalled == STALL_TICKS) m.reg[B2L_SD_RINTSTS / 4] |= B2L_SD_INT_HTO;
            } else {
                m.stalled = 0;
                if (n > block - at) n = block - at;
            }
        }
        m.arrived += n; m.level += n;
        if (m.arrived == end && n) {
            if (m.short_data) m.reg[B2L_SD_RINTSTS / 4] |= B2L_SD_INT_DTO;
            else data_done();
        }
    } else if (m.state == RECEIVING && m.level) {
        /* The card takes what the FIFO holds. */
        m.level = m.trickle && m.level > 7 ? m.level - 7 : 0;
        if (!m.level && m.moved == m.total) data_done();
    }
    engine_step();
}

static uint32_t mock_read(void *context, uint32_t offset)
{
    (void)context;
    assert(offset < 0x400 && offset % 4 == 0);
    if (offset == B2L_SD_RINTSTS) tick();
    if (offset == B2L_SD_STATUS) {
        uint32_t value = 0;
        if (m.stuck_busy) return B2L_SD_STATUS_BUSY;
        tick();
        if (m.busy) { m.busy--; value |= B2L_SD_STATUS_BUSY; }
        return value | m.level << 17;
    }
    if (offset == B2L_SD_IDSTS) {
        tick();
        /* A read in progress, nothing granted: waiting for a write request. */
        return m.idsts | (m.dma_cmd == 1 && !m.engine_done && engine_on() && !m.grant ? 5U << 13 : 0);
    }
    if (offset == B2L_SD_TCBCNT) return (m.dma_cmd == 1 ? m.arrived : m.moved) * m.item;
    if (offset == B2L_SD_TBBCNT) return m.moved * m.item;
    if (offset == B2L_SD_FIFO || offset == B2L_SD_FIFO + 4) {
        uint32_t value;
        assert(!(m.reg[B2L_SD_CTRL / 4] & B2L_SD_CTRL_IDMAC));
        assert(m.state == SENDING || m.level);
        assert(m.level && (offset == B2L_SD_FIFO) == !m.half_word);
        memcpy(&value, m.image + m.lba * 512 + m.moved * m.item + (m.half_word ? 4 : 0), 4);
        if (m.item == 4 || m.half_word) {
            m.half_word = 0; m.moved++; m.level--;
            if (m.crc_times && m.moved == m.crc_at) { m.crc_times--; m.reg[B2L_SD_RINTSTS / 4] |= B2L_SD_INT_DCRC; }
        } else m.half_word = 1;
        return value;
    }
    return m.reg[offset / 4];
}

static void mock_write(void *context, uint32_t offset, uint32_t value)
{
    (void)context;
    assert(offset < 0x400 && offset % 4 == 0);
    switch (offset) {
    case B2L_SD_CTRL:
        if (value & B2L_SD_CTRL_FIFO_RESET) { m.fifo_resets++; m.level = 0; m.half_word = 0; m.grant = 0; }
        if (value & B2L_SD_CTRL_RESET) {
            m.ctrl_resets++;
            if (m.reset_clears_thld) m.reg[B2L_SD_CDTHRCTL / 4] = 0;
        }
        if (value & B2L_SD_CTRL_DMA_RESET) { m.dma_resets++; m.engine_done = 0; m.dma_cmd = 0; }
        /* Either reset needs the sample selection parked. */
        if (value & 7U) assert(!(m.reg[B2L_SD_CLKSEL_WIDE / 4] & ((3U << 6) | 7U)));
        m.reg[offset / 4] = m.reset_stuck ? value : value & ~7U;
        return;
    case B2L_SD_RINTSTS:
        m.reg[offset / 4] &= ~value;
        return;
    case B2L_SD_CMD:
        assert(value & B2L_SD_CMD_START);
        m.reg[offset / 4] = value & ~B2L_SD_CMD_START;
        command(value);
        return;
    case B2L_SD_BMOD:
        if (value & B2L_SD_BMOD_SWRESET) {
            m.idmac_resets++; m.dma_cmd = 0; m.engine_done = 0; m.poll_demanded = 0;
        }
        m.reg[offset / 4] = value & ~B2L_SD_BMOD_SWRESET;
        return;
    case B2L_SD_PLDMND:
        m.poll_demanded = 1;
        return;
    case B2L_SD_DBADDRL: case B2L_SD_DBADDRU:
        m.reg[offset / 4] = value;
        m.dbaddr = (uint64_t)m.reg[B2L_SD_DBADDRU / 4] << 32 | m.reg[B2L_SD_DBADDRL / 4];
        return;
    case B2L_SD_IDSTS:
        m.idsts &= ~value;
        return;
    case B2L_SD_IDINTEN:
        m.reg[offset / 4] = value;
        return;
    case B2L_SD_CDTHRCTL:
        /* Only ever the firmware's value, put back after a reset, or off
         * for an engine read. */
        assert(value == m.inherited_thld || !value);
        m.reg[offset / 4] = value;
        return;
    case B2L_SD_FIFOTH:
        /* Only while no data moves. */
        assert(m.state == IDLE_TRAN || m.state == STANDBY || !m.dma_cmd || !engine_on());
        if (m.fifoth_drop == 2 || (m.fifoth_drop == 1 && value == LINUX_FIFOTH)) return;
        m.reg[offset / 4] = value;
        return;
    case B2L_SD_AXI_CTRL:
        /* Nothing but the non-blocking write bit changes. */
        assert(!((value ^ m.reg[offset / 4]) & ~B2L_SD_AXI_NON_BLOCKING_WRITE));
        m.reg[offset / 4] = value;
        return;
    case B2L_SD_FIFO: case B2L_SD_FIFO + 4:
        assert(!(m.reg[B2L_SD_CTRL / 4] & B2L_SD_CTRL_IDMAC));
        assert(m.state == RECEIVING && m.moved < m.total && m.level < B2L_SD_FIFO_DEPTH);
        assert((offset == B2L_SD_FIFO) == !m.half_word);
        memcpy(m.image + m.lba * 512 + m.moved * m.item + (m.half_word ? 4 : 0), &value, 4);
        if (m.item == 4 || m.half_word) {
            m.half_word = 0; m.moved++; m.level++;
            if (m.crc_times && m.moved == m.crc_at) { m.crc_times--; m.reg[B2L_SD_RINTSTS / 4] |= B2L_SD_INT_DCRC; }
        } else m.half_word = 1;
        return;
    case B2L_SD_PWREN: case B2L_SD_CLKENA: case B2L_SD_TMOUT: case B2L_SD_BLKSIZ:
    case B2L_SD_BYTCNT: case B2L_SD_INTMSK: case B2L_SD_CMDARG: case B2L_SD_CLKSEL_WIDE:
        m.reg[offset / 4] = value;
        return;
    default:
        /* The data path may not write anything else: no clock divider, bus
         * width, voltage (UHS_REG), timing or power register. */
        assert(!"unexpected register write");
    }
}
static uint64_t mock_clock(void *context) { (void)context; return ++m.now; }
static void mock_pause(void *context) { (void)context; m.now += 10; }

/* The data moves with the status reads, so a sleep stands for the pauses it
 * replaces. Only a DMA read may sleep: once for what the bus needs, less an
 * eighth, from 64 blocks on, and then in short steps. */
static int sleeping;
static unsigned long_sleeps, short_sleeps;
static void mock_sleep(void *context, uint64_t ticks)
{
    (void)context;
    assert(m.dma_cmd == 1 && (engine_on() || (m.idsts & B2L_SD_IDSTS_FBE)));
    if (ticks != 44) {
        uint64_t least = (uint64_t)m.reg[B2L_SD_BYTCNT / 4] / 512 * 132;
        assert(m.reg[B2L_SD_BYTCNT / 4] >= 64 * 512 && ticks == least - least / 8);
        long_sleeps++;
    } else {
        short_sleeps++;
    }
    for (uint64_t t = 0; t < ticks; t += 11) { tick(); m.now += 11; }
}

static struct b2l_sd_io io;
static void fresh(unsigned item)
{
    memset(&m, 0, sizeof(m));
    m.item = item;
    m.reg[B2L_SD_VERID / 4] = 0x5342270aU;
    m.reg[B2L_SD_HCON / 4] = (item == 8 ? 2U : 1U) << 7 | 1U << 27;
    m.reg[B2L_SD_CTRL / 4] = B2L_SD_CTRL_INT_ENABLE;
    m.reg[B2L_SD_INTMSK / 4] = 0xffff;
    m.reg[B2L_SD_PWREN / 4] = 1; m.reg[B2L_SD_CLKENA / 4] = 1; m.reg[B2L_SD_CTYPE / 4] = 1;
    m.reg[B2L_SD_CLKSEL_WIDE / 4] = 3U << 24 | 2U << 16 | 3U;
    m.reg[B2L_SD_RINTSTS / 4] = 0x1234;
    m.reg[B2L_SD_FIFOTH / 4] = FIRMWARE_FIFOTH;
    m.reg[B2L_SD_AXI_CTRL / 4] = 0x10000;
    m.busy_after_write = 3;
    memset(cpu, 0, sizeof(cpu)); memset(dram, 0, sizeof(dram)); memset(synced, 0, sizeof(synced));
    cleans = flushes = 0;
    for (size_t i = 0; i < sizeof(m.image); i++) m.image[i] = (unsigned char)(i * 31 + i / 512);
    io = (struct b2l_sd_io){ .read = mock_read, .write = mock_write, .clock = mock_clock,
        .pause = mock_pause, .command_ticks = 1000, .data_ticks = 5000, .busy_ticks = 10000 };
    if (sleeping) { io.sleep = mock_sleep; io.block_ticks = 132; io.poll_ticks = 44; }
}

static struct b2l_sd_dma dma;
/* The engine's memory: ring at the start of the arena, bounce buffer after. */
static void dma_on(uint32_t buffer_bytes)
{
    /* One budget for the whole transfer (PIO restarts it on every item):
     * long enough for 128 KiB trickling in five items at a time. */
    io.data_ticks = 200000;
    dma = (struct b2l_sd_dma){ .ring = (struct b2l_sd_desc *)cpu, .ring_pa = ARENA_PA,
        .ring_count = 4096 / sizeof(struct b2l_sd_desc), .buffer = cpu + 4096, .buffer_pa = ARENA_PA + 4096,
        .buffer_bytes = buffer_bytes, .clean = mock_clean, .flush = mock_flush };
    io.dma = &dma;
}
/* Nothing of the engine is left running between transfers. */
static void assert_engine_off(void)
{
    assert(!(m.reg[B2L_SD_CTRL / 4] & (B2L_SD_CTRL_IDMAC | B2L_SD_CTRL_DMA_ENABLE | B2L_SD_CTRL_INT_ENABLE)));
    assert(!(m.reg[B2L_SD_BMOD / 4] & B2L_SD_BMOD_ENABLE) && !m.idsts && !m.reg[B2L_SD_IDINTEN / 4]);
    /* Programmed I/O gets the firmware's thresholds back. */
    assert(m.reg[B2L_SD_FIFOTH / 4] == FIRMWARE_FIFOTH && m.reg[B2L_SD_CDTHRCTL / 4] == m.inherited_thld);
}

static void inherit_tests(void)
{
    fresh(8);
    assert(b2l_sd_inherit(&io) == B2L_SD_OK && io.fifo_words == 2 && io.clksel == B2L_SD_CLKSEL_WIDE);
    assert(!m.reg[B2L_SD_INTMSK / 4] && !(m.reg[B2L_SD_CTRL / 4] & B2L_SD_CTRL_INT_ENABLE));
    assert(m.reg[B2L_SD_TMOUT / 4] == 0xffffffffU && m.status_queries == 1 && !m.stops);
    /* The inherited bus setup is never rewritten. */
    assert(m.reg[B2L_SD_CLKSEL_WIDE / 4] == (3U << 24 | 2U << 16 | 3U) && m.reg[B2L_SD_CTYPE / 4] == 1);
    fresh(4); assert(b2l_sd_inherit(&io) == B2L_SD_OK && io.fifo_words == 1);
    fresh(8); m.reg[B2L_SD_VERID / 4] = 0x5342210aU; assert(b2l_sd_inherit(&io) == B2L_SD_UNSUPPORTED && !m.commands);
    fresh(8); m.reg[B2L_SD_HCON / 4] = 0; assert(b2l_sd_inherit(&io) == B2L_SD_UNSUPPORTED && !m.commands);
    fresh(8); m.reg[B2L_SD_CTRL / 4] |= B2L_SD_CTRL_IDMAC; assert(b2l_sd_inherit(&io) == B2L_SD_BUSY && !m.commands);
    fresh(8); m.reg[B2L_SD_CTRL / 4] |= B2L_SD_CTRL_RESET; assert(b2l_sd_inherit(&io) == B2L_SD_BUSY);
    fresh(8); m.reg[B2L_SD_CMD / 4] = B2L_SD_CMD_START; assert(b2l_sd_inherit(&io) == B2L_SD_BUSY);
    fresh(8); m.reg[B2L_SD_PWREN / 4] = 0; assert(b2l_sd_inherit(&io) == B2L_SD_UNSUPPORTED && !m.commands);
    fresh(8); m.reg[B2L_SD_CLKENA / 4] = 0; assert(b2l_sd_inherit(&io) == B2L_SD_UNSUPPORTED);
    fresh(8); m.reg[B2L_SD_CTYPE / 4] = 1U << 16; assert(b2l_sd_inherit(&io) == B2L_SD_UNSUPPORTED);
    /* Refusals above happen before any interrupt or timeout register changes. */
    assert(m.reg[B2L_SD_INTMSK / 4] == 0xffff);
    fresh(8); m.state = STANDBY; assert(b2l_sd_inherit(&io) == B2L_SD_CARD_ERROR);
    fresh(8); m.sticky = 1U << 19; assert(b2l_sd_inherit(&io) == B2L_SD_CARD_ERROR);
    fresh(8); m.stuck_busy = 1; assert(b2l_sd_inherit(&io) == B2L_SD_TIMEOUT && !m.commands);
    fresh(8); m.gone = 1; assert(b2l_sd_inherit(&io) == B2L_SD_NO_RESPONSE);
    fresh(8); io.busy_ticks = 0; assert(b2l_sd_inherit(&io) == B2L_SD_BAD_ARGUMENT);
}

/* What the UHS firmware leaves: 1.8 V signalling, SDR104 timing with the
 * divider in the drive field and a tuned sample phase, the card read
 * threshold at one block. Taken over as is; DDR is refused. */
static void uhs_inherit_tests(void)
{
    const uint32_t clksel = 3U << 24 | 3U << 16 | 5U, thld = 512U << 16 | 1U;
    unsigned char out[4096];
    struct b2l_sd_result r;
    fresh(8);
    m.reg[B2L_SD_UHS_REG / 4] = B2L_SD_UHS_1V8; m.reg[B2L_SD_CLKSEL_WIDE / 4] = clksel;
    m.reg[B2L_SD_CDTHRCTL / 4] = m.inherited_thld = thld;
    assert(b2l_sd_inherit(&io) == B2L_SD_OK && io.uhs_reg == B2L_SD_UHS_1V8 && io.cdthrctl == thld);
    assert(b2l_sd_dma_capable(&io));
    assert(!b2l_sd_read_blocks(&io, 3, 8, out) && !memcmp(out, m.image + 3 * 512, 4096));
    /* A controller reset that loses the threshold gets the firmware's back;
     * timing (with the tuned phase) and voltage are never rewritten. */
    m.reset_clears_thld = 1; m.crc_at = 20; m.crc_times = 1;
    assert(!b2l_sd_transfer(&io, 0, 3, 8, out, 3, &r) && r.attempts == 2 && m.ctrl_resets == 1);
    assert(m.reg[B2L_SD_CDTHRCTL / 4] == thld && m.reg[B2L_SD_CLKSEL_WIDE / 4] == clksel);
    assert(m.reg[B2L_SD_UHS_REG / 4] == B2L_SD_UHS_1V8 && !memcmp(out, m.image + 3 * 512, 4096));
    /* Without a threshold nothing is written there. */
    fresh(8); m.reset_clears_thld = 1; assert(!b2l_sd_inherit(&io) && !io.cdthrctl);
    m.crc_at = 20; m.crc_times = 1; assert(!b2l_sd_transfer(&io, 0, 3, 8, out, 3, &r) && r.attempts == 2);
    fresh(8); m.reg[B2L_SD_UHS_REG / 4] = B2L_SD_UHS_1V8 | B2L_SD_UHS_DDR;
    assert(b2l_sd_inherit(&io) == B2L_SD_UNSUPPORTED && !m.commands && m.reg[B2L_SD_INTMSK / 4] == 0xffff);
    /* 32-bit descriptors or an external DMA interface: programmed I/O only. */
    fresh(8); m.reg[B2L_SD_HCON / 4] &= ~B2L_SD_HCON_ADDR64; assert(!b2l_sd_inherit(&io) && !b2l_sd_dma_capable(&io));
    fresh(8); m.reg[B2L_SD_HCON / 4] |= 2U << 16; assert(!b2l_sd_inherit(&io) && !b2l_sd_dma_capable(&io));
}

static void dma_read_tests(unsigned item, int trickle, int latch)
{
    static unsigned char out[131072 + 2];
    struct b2l_sd_result r;
    fresh(item); m.trickle = trickle; m.no_status_latch = !latch;
    assert(!b2l_sd_inherit(&io)); dma_on(131072);
    memset(out, 0xa5, sizeof(out));
    /* One block, one descriptor; then 64 KiB and the whole bounce buffer
     * (32 descriptors), open ended with the automatic stop. */
    assert(!b2l_sd_dma_read_blocks(&io, 7, 1, out + 1) && !memcmp(out + 1, m.image + 7 * 512, 512));
    assert(out[0] == 0xa5 && out[513] == 0xa5 && m.dma_commands == 1 && m.state == IDLE_TRAN);
    assert_engine_off();
    assert(!b2l_sd_dma_read_blocks(&io, 100, 128, out + 1) && !memcmp(out + 1, m.image + 100 * 512, 65536));
    assert(!b2l_sd_dma_read_blocks(&io, BLOCKS - 256, 256, out + 1));
    assert(!memcmp(out + 1, m.image + (BLOCKS - 256) * 512, 131072) && out[131073] == 0xa5);
    assert(!sleeping == !long_sleeps && !(long_sleeps % 2));
    assert(m.dma_commands == 3 && m.idmac_resets == 3 && m.dma_resets == 3 && !m.stops);
    assert_engine_off();
    /* Larger than the bounce buffer: not by DMA. The transfer picks PIO. */
    assert(b2l_sd_dma_read_blocks(&io, 0, 257, out) == B2L_SD_BAD_ARGUMENT && m.dma_commands == 3);
    assert(!b2l_sd_use_dma(&io, 0, 257) && b2l_sd_use_dma(&io, 0, 256));
    assert(!b2l_sd_transfer(&io, 0, 0, 1, out, 3, &r) && r.dma == 1 && m.dma_commands == 4);
    /* Out of range is the card's answer; the engine is stopped again. */
    assert(b2l_sd_dma_read_blocks(&io, BLOCKS, 1, out) == B2L_SD_CARD_ERROR);
    assert_engine_off();
    assert(!m.ctrl_resets && !m.clock_updates);
    io.dma = NULL;
}

static void dma_write_tests(unsigned item, int trickle, int latch)
{
    static unsigned char in[131072 + 1];
    unsigned char before[sizeof(m.image)];
    struct b2l_sd_result r;
    fresh(item); m.trickle = trickle; m.no_status_latch = !latch;
    assert(!b2l_sd_inherit(&io)); dma_on(131072);
    for (size_t i = 0; i < sizeof(in); i++) in[i] = (unsigned char)(i * 13 + 5);
    memcpy(before, m.image, sizeof(before));
    unsigned queries = m.status_queries;
    assert(!b2l_sd_dma_write_blocks(&io, 9, 1, in + 1) && !memcmp(m.image + 9 * 512, in + 1, 512));
    assert(m.status_queries == queries + 1 && !m.busy && m.state == IDLE_TRAN);
    assert(!b2l_sd_dma_write_blocks(&io, 200, 256, in + 1) && !memcmp(m.image + 200 * 512, in + 1, 131072));
    assert(!memcmp(m.image, before, 9 * 512) && !memcmp(m.image + 456 * 512, before + 456 * 512, sizeof(before) - 456 * 512));
    assert(m.status_queries == queries + 2 && m.dma_commands == 2);
    assert_engine_off();
    /* Read back by programmed I/O: the first-write check of the transport. */
    assert(!b2l_sd_pio_compare(&io, 200, 256, in + 1));
    assert(b2l_sd_pio_compare(&io, 200, 2, in) == B2L_SD_DMA_ERROR);
    /* A late programming error, as with PIO. */
    m.program_error_times = 1;
    assert(b2l_sd_dma_write_blocks(&io, 3, 2, in) == B2L_SD_CARD_ERROR);
    /* DMA for reads only: writes go through the FIFO. */
    dma.reads_only = 1; unsigned dma_commands = m.dma_commands;
    assert(!b2l_sd_transfer(&io, 1, 40, 8, in, 3, &r) && !r.dma && m.dma_commands == dma_commands);
    assert(!memcmp(m.image + 40 * 512, in, 4096));
    assert(!b2l_sd_transfer(&io, 0, 40, 8, in + 4096, 3, &r) && r.dma == 1 && !memcmp(in + 4096, m.image + 40 * 512, 4096));
    assert(!m.stops);
    io.dma = NULL;
}

static void dma_fault_tests(void)
{
    static unsigned char buffer[65536];
    struct b2l_sd_result r;
    /* Fatal bus error: an engine failure, retried by PIO, data still right. */
    fresh(8); assert(!b2l_sd_inherit(&io)); dma_on(131072);
    m.fbe_at = 100; m.fbe_times = 1;
    assert(!b2l_sd_transfer(&io, 0, 20, 64, buffer, 3, &r));
    assert(r.attempts == 2 && r.dma == 1 && r.dma_errors == 1 && r.error == B2L_SD_DMA_ERROR && !r.lost);
    assert((r.idsts & B2L_SD_IDSTS_FBE) && !memcmp(buffer, m.image + 20 * 512, 32768));
    assert(m.stops == 1 && m.ctrl_resets == 1 && m.dma_resets >= 2);
    assert_engine_off();
    for (size_t i = 0; i < sizeof(buffer); i++) buffer[i] = (unsigned char)(i * 3 + 1);
    m.fbe_at = 10; m.fbe_times = 1;
    assert(!b2l_sd_transfer(&io, 1, 60, 16, buffer, 3, &r) && r.attempts == 2 && r.dma_errors == 1);
    assert(!memcmp(m.image + 60 * 512, buffer, 8192));
    /* A CRC error is the card's, not the engine's: retried by DMA. */
    m.crc_at = 300; m.crc_times = 1;
    assert(!b2l_sd_transfer(&io, 0, 20, 64, buffer, 3, &r) && r.attempts == 2 && r.dma == 2 && !r.dma_errors);
    assert(r.error == B2L_SD_IO_ERROR && !memcmp(buffer, m.image + 20 * 512, 32768));
    /* Too little data: the engine never finishes (DMA error), PIO sees the
     * card send too little; bounded, card still usable. */
    m.short_data = 1;
    assert(b2l_sd_transfer(&io, 0, 20, 8, buffer, 3, &r) == B2L_SD_IO_ERROR && r.attempts == 3);
    assert(r.dma == 1 && r.dma_errors == 1 && !r.lost);
    m.short_data = 0;
    assert(!b2l_sd_transfer(&io, 0, 0, 4, buffer, 3, &r) && r.attempts == 1 && r.dma == 1);
    /* Descriptors not cleaned to memory: the engine finds none, nothing
     * reaches the caller, and the transfer completes by PIO. */
    fresh(8); assert(!b2l_sd_inherit(&io)); dma_on(131072); dma.clean = mock_no_op;
    assert(b2l_sd_dma_run(&io, 0, 0, 64) == B2L_SD_DMA_ERROR && (dma.last_idsts & B2L_SD_IDSTS_DU));
    assert(dma.dump.valid);
    assert(!b2l_sd_recover(&io));
    assert_engine_off();
    /* (The failure report's look at the descriptors was a flush, which
     * wrote them back; memory loses them again.) */
    memset(dram, 0, 4096);
    assert(!b2l_sd_transfer(&io, 0, 0, 64, buffer, 3, &r) && r.dma_errors == 1 && !memcmp(buffer, m.image, 32768));
    /* No invalidate after the transfer: the CPU would read stale lines.
     * Only the self-test against PIO can tell. */
    fresh(8); assert(!b2l_sd_inherit(&io)); dma_on(131072);
    assert(!b2l_sd_dma_self_test(&io, 0, 128) && !b2l_sd_dma_self_test(&io, BLOCKS - 8, 8));
    dma.flush = mock_no_op;
    assert(b2l_sd_dma_self_test(&io, 0, 128) == B2L_SD_DMA_ERROR);
    assert(b2l_sd_dma_self_test(&io, 0, 0) == B2L_SD_BAD_ARGUMENT);
    /* The completion status bits are never latched: done by the descriptor
     * handed back in memory (covered by the latch=0 runs), and a card that
     * goes away mid-DMA loses the card, not the engine. */
    fresh(8); assert(!b2l_sd_inherit(&io)); dma_on(131072); m.gone = 1;
    assert(b2l_sd_transfer(&io, 0, 0, 1, buffer, 3, &r) == B2L_SD_NO_RESPONSE && r.lost);
    assert_engine_off();
    io.dma = NULL;
}

/* SDR104 as the UHS firmware leaves it: the card read threshold at one
 * block, FIFO thresholds for programmed I/O. */
static void fresh_sdr104(void)
{
    fresh(8);
    m.reg[B2L_SD_UHS_REG / 4] = B2L_SD_UHS_1V8; m.reg[B2L_SD_CLKSEL_WIDE / 4] = 3U << 24 | 3U << 16 | 5U;
    m.reg[B2L_SD_CDTHRCTL / 4] = m.inherited_thld = 512U << 16 | 1U;
    assert(!b2l_sd_inherit(&io) && io.fifoth == FIRMWARE_FIFOTH);
    dma_on(131072);
}
static unsigned reports;
static int reported_variant[8], reported_error[8];
static struct b2l_sd_dma_dump reported_dump[8];
static void note_report(struct b2l_sd_io *host, int variant, int error)
{
    assert(reports < 8);
    reported_variant[reports] = variant; reported_error[reports] = error;
    reported_dump[reports++] = host->dma->dump;
}

/* The engine against the card read threshold: the failure of the first
 * device run, the thresholds that avoid it, and the ladder of variants. */
static void dma_threshold_tests(void)
{
    static unsigned char buffer[131072];
    struct b2l_sd_result r;
    int lost = 1;
    /* The values themselves: Linux's for 512-byte blocks on either FIFO. */
    fresh(8); assert(!b2l_sd_inherit(&io));
    assert(b2l_sd_dma_fifoth(&io, B2L_SD_DMA_LINUX) == LINUX_FIFOTH);
    assert(b2l_sd_dma_fifoth(&io, B2L_SD_DMA_NO_READ_THRESHOLD) == LINUX_FIFOTH);
    assert(b2l_sd_dma_fifoth(&io, B2L_SD_DMA_SINGLE) == 0x00000020U);
    fresh(4); assert(!b2l_sd_inherit(&io) && b2l_sd_dma_fifoth(&io, B2L_SD_DMA_LINUX) == LINUX_FIFOTH);

    /* The first device run: the engine on the firmware's thresholds. Bursts
     * of 8 above 31 leave items in the FIFO after the first block, the
     * threshold never lets the second start, host timeout. Seen as an engine
     * failure, with the registers of that moment kept. */
    fresh_sdr104(); m.fifoth_drop = 2;
    assert(b2l_sd_dma_run(&io, 0, 0, 128) == B2L_SD_DMA_ERROR);
    assert((io.last_rintsts & B2L_SD_INT_HTO) && !(io.last_rintsts & B2L_SD_INT_DTO));
    assert(dma.dump.valid && dma.dump.fifoth == FIRMWARE_FIFOTH && (dma.dump.rintsts & B2L_SD_INT_HTO));
    assert(B2L_SD_STATUS_FIFO(dma.dump.status) == 24 && B2L_SD_IDSTS_FSM(dma.dump.idsts) == 5);
    assert(dma.dump.tcbcnt == 512 && dma.dump.tbbcnt == 512 - 24 * 8 && dma.dump.bytcnt == 65536);
    assert(dma.dump.dbaddr == ARENA_PA && dma.dump.descriptors == 16);
    assert((dma.dump.ctrl & (B2L_SD_CTRL_IDMAC | B2L_SD_CTRL_DMA_ENABLE)) == (B2L_SD_CTRL_IDMAC | B2L_SD_CTRL_DMA_ENABLE));
    assert(dma.dump.bmod == (B2L_SD_BMOD_ENABLE | B2L_SD_BMOD_FIXED_BURST) && dma.dump.cdthrctl == m.inherited_thld);
    assert((dma.dump.first_des0 & B2L_SD_DESC_OWN) && (dma.dump.last_des0 & B2L_SD_DESC_LD));
    assert(!b2l_sd_recover(&io));
    assert_engine_off();
    /* The same through the transfer: one engine failure, then PIO. */
    assert(!b2l_sd_transfer(&io, 0, 20, 64, buffer, 3, &r) && r.attempts == 2 && r.dma == 1 && r.dma_errors == 1);
    assert(r.error == B2L_SD_DMA_ERROR && (r.rintsts & B2L_SD_INT_HTO) && !memcmp(buffer, m.image + 20 * 512, 32768));
    /* One block alone fits whatever the thresholds are (end of data). */
    assert(!b2l_sd_dma_read_blocks(&io, 5, 1, buffer) && !memcmp(buffer, m.image + 5 * 512, 512));

    /* With the engine's own thresholds the same reads pass at the first
     * variant, and programmed I/O has the firmware's again afterwards. */
    fresh_sdr104(); reports = 0;
    assert(!b2l_sd_dma_probe(&io, 0, 128, BLOCKS - 8, 8, note_report, &lost) && !lost && !reports);
    assert(dma.variant == B2L_SD_DMA_LINUX && m.fifoth_at_command == FIRMWARE_FIFOTH); /* the last PIO compare */
    assert(m.reg[B2L_SD_AXI_CTRL / 4] == (0x10000U | B2L_SD_AXI_NON_BLOCKING_WRITE));
    assert_engine_off();
    assert(!b2l_sd_transfer(&io, 0, 100, 256, buffer, 3, &r) && r.dma == 1 && !r.error);
    assert(!memcmp(buffer, m.image + 100 * 512, 131072));
    assert(m.fifoth_at_command == LINUX_FIFOTH && m.thld_at_command == m.inherited_thld);
    assert(!m.ctrl_resets && !m.stops);
    for (size_t i = 0; i < 65536; i++) buffer[i] = (unsigned char)(i * 11 + 3);
    assert(!b2l_sd_transfer(&io, 1, 300, 128, buffer, 3, &r) && r.dma == 1 && !r.error);
    assert(m.fifoth_at_command == LINUX_FIFOTH);
    assert(!memcmp(m.image + 300 * 512, buffer, 65536));
    assert_engine_off();
    /* Trickling data: the level at a block end is still a whole burst. */
    fresh_sdr104(); m.trickle = 1;
    assert(!b2l_sd_dma_probe(&io, 0, 128, BLOCKS - 8, 8, note_report, &lost) && dma.variant == B2L_SD_DMA_LINUX);

    /* A core that does not take Linux's value: single-item bursts drain
     * the FIFO whatever happens, second variant. */
    fresh_sdr104(); m.fifoth_drop = 1; reports = 0;
    assert(!b2l_sd_dma_probe(&io, 0, 128, BLOCKS - 8, 8, note_report, &lost) && !lost);
    assert(dma.variant == B2L_SD_DMA_SINGLE && reports == 1 && reported_variant[0] == B2L_SD_DMA_LINUX);
    assert(reported_error[0] == B2L_SD_DMA_ERROR && reported_dump[0].valid && (reported_dump[0].rintsts & B2L_SD_INT_HTO));
    assert(!b2l_sd_transfer(&io, 0, 100, 256, buffer, 3, &r) && r.dma == 1 && m.fifoth_at_command == 0x20U);
    assert(!memcmp(buffer, m.image + 100 * 512, 131072));
    assert_engine_off();

    /* Thresholds that cannot be changed at all: only without the card read
     * threshold does the engine get through. It is off for engine reads
     * only, and a data error then counts against the engine. */
    fresh_sdr104(); m.fifoth_drop = 2; reports = 0;
    assert(!b2l_sd_dma_probe(&io, 0, 128, BLOCKS - 8, 8, note_report, &lost) && !lost);
    assert(dma.variant == B2L_SD_DMA_NO_READ_THRESHOLD && reports == 2 && reported_variant[1] == B2L_SD_DMA_SINGLE);
    assert(m.thld_at_command == m.inherited_thld); /* the last PIO compare */
    assert(!b2l_sd_transfer(&io, 0, 100, 256, buffer, 3, &r) && r.dma == 1 && !m.thld_at_command);
    assert_engine_off();
    assert(!b2l_sd_transfer(&io, 1, 300, 8, buffer, 3, &r) && r.dma == 1 && !r.error);
    m.crc_at = 300; m.crc_times = 1;
    assert(!b2l_sd_transfer(&io, 0, 20, 64, buffer, 3, &r) && r.attempts == 2 && r.dma == 1 && r.dma_errors == 1);
    assert(!memcmp(buffer, m.image + 20 * 512, 32768));
    assert_engine_off();

    /* Nothing works: every variant reported, the wrapper as firmware left
     * it, the card still good for programmed I/O. */
    fresh_sdr104(); m.fbe_at = 40; m.fbe_times = 99; reports = 0;
    assert(b2l_sd_dma_probe(&io, 0, 128, BLOCKS - 8, 8, note_report, &lost) == B2L_SD_DMA_ERROR && !lost);
    assert(reports == 3 && reported_variant[2] == B2L_SD_DMA_NO_READ_THRESHOLD && dma.variant == B2L_SD_DMA_LINUX);
    assert((reported_dump[0].idsts & B2L_SD_IDSTS_FBE) && reported_dump[0].fifoth == LINUX_FIFOTH);
    assert(reported_dump[1].fifoth == 0x20U && !reported_dump[2].cdthrctl);
    assert(m.reg[B2L_SD_AXI_CTRL / 4] == 0x10000U);
    assert_engine_off();
    io.dma = NULL;
    assert(!b2l_sd_read_blocks(&io, 3, 8, buffer) && !memcmp(buffer, m.image + 3 * 512, 4096));
    /* No read threshold to turn off (not SDR104): two variants only. A
     * result that merely differs from PIO has no dump. */
    fresh(8); assert(!b2l_sd_inherit(&io)); dma_on(131072); dma.flush = mock_no_op; reports = 0;
    assert(b2l_sd_dma_probe(&io, 0, 128, 0, 0, note_report, &lost) == B2L_SD_DMA_ERROR && !lost);
    assert(reports == 2 && !reported_dump[0].valid && !reported_dump[1].valid);
    /* The card goes away during the probe: lost. */
    fresh_sdr104(); m.gone = 1; reports = 0;
    assert(b2l_sd_dma_probe(&io, 0, 128, 0, 0, note_report, &lost) == B2L_SD_NO_RESPONSE && lost && reports == 1);
    io.dma = NULL;
}

static void read_tests(unsigned item, int trickle)
{
    unsigned char out[65536 + 2], copy[sizeof(m.image)];
    fresh(item); m.trickle = trickle; assert(!b2l_sd_inherit(&io));
    memcpy(copy, m.image, sizeof(copy));
    memset(out, 0xa5, sizeof(out));
    /* Unaligned destination, single block. */
    assert(!b2l_sd_read_blocks(&io, 7, 1, out + 1));
    assert(!memcmp(out + 1, copy + 7 * 512, 512) && out[0] == 0xa5 && out[513] == 0xa5);
    assert(m.state == IDLE_TRAN && !m.stops);
    /* The transfer ceiling, open ended with the automatic stop. */
    memset(out, 0xa5, sizeof(out));
    assert(!b2l_sd_read_blocks(&io, BLOCKS - 128, 128, out + 1));
    assert(!memcmp(out + 1, copy + (BLOCKS - 128) * 512, 65536) && out[65537] == 0xa5);
    assert(m.state == IDLE_TRAN && !memcmp(m.image, copy, sizeof(copy)));
    /* Out of range is the card's own answer; nothing is transferred. */
    assert(b2l_sd_read_blocks(&io, BLOCKS, 1, out) == B2L_SD_CARD_ERROR && m.state == IDLE_TRAN);
    assert(b2l_sd_read_blocks(&io, BLOCKS - 1, 2, out) == B2L_SD_CARD_ERROR);
    assert(b2l_sd_read_blocks(&io, 0, 0, out) == B2L_SD_BAD_ARGUMENT);
    assert(b2l_sd_read_blocks(&io, 0, 1, NULL) == B2L_SD_BAD_ARGUMENT);
    assert(!m.ctrl_resets && !m.clock_updates);
}

static void write_tests(unsigned item, int trickle)
{
    unsigned char in[65536 + 1], before[sizeof(m.image)];
    fresh(item); m.trickle = trickle; assert(!b2l_sd_inherit(&io));
    for (size_t i = 0; i < sizeof(in); i++) in[i] = (unsigned char)(i * 13 + 5);
    memcpy(before, m.image, sizeof(before));
    unsigned queries = m.status_queries;
    assert(!b2l_sd_write_blocks(&io, 9, 1, in + 1));
    assert(!memcmp(m.image + 9 * 512, in + 1, 512));
    assert(!memcmp(m.image, before, 9 * 512) && !memcmp(m.image + 10 * 512, before + 10 * 512, sizeof(before) - 10 * 512));
    /* Programming is waited out and confirmed by a status read. */
    assert(m.status_queries == queries + 1 && !m.busy && m.state == IDLE_TRAN);
    assert(!b2l_sd_write_blocks(&io, 100, 128, in + 1));
    assert(!memcmp(m.image + 100 * 512, in + 1, 65536) && m.status_queries == queries + 2);
    assert(!memcmp(m.image + 228 * 512, before + 228 * 512, sizeof(before) - 228 * 512));
    assert(b2l_sd_write_blocks(&io, BLOCKS, 1, in) == B2L_SD_CARD_ERROR);
    assert(b2l_sd_write_blocks(&io, 0, 0, in) == B2L_SD_BAD_ARGUMENT);
    /* Busy released before the card is back in the transfer state. */
    /* (The write command's own response shows the first of the three.) */
    m.settling = 3; queries = m.status_queries;
    assert(!b2l_sd_write_blocks(&io, 11, 1, in) && m.status_queries == queries + 3);
    m.settling = 1U << 30;
    assert(b2l_sd_write_blocks(&io, 11, 1, in) == B2L_SD_TIMEOUT); m.settling = 0;
    /* A programming failure the card reports only afterwards. */
    m.program_error_times = 1;
    assert(b2l_sd_write_blocks(&io, 3, 2, in) == B2L_SD_CARD_ERROR);
    assert(!b2l_sd_write_blocks(&io, 3, 2, in));
    assert(!m.ctrl_resets && !m.stops);
}

static void recovery_tests(void)
{
    unsigned char buffer[8192], copy[sizeof(m.image)];
    struct b2l_sd_result r;
    /* One corrupted read: stopped, checked, repeated. */
    fresh(8); assert(!b2l_sd_inherit(&io)); memcpy(copy, m.image, sizeof(copy));
    m.crc_at = 70; m.crc_times = 1;
    assert(!b2l_sd_transfer(&io, 0, 20, 16, buffer, 3, &r));
    assert(r.attempts == 2 && r.error == B2L_SD_IO_ERROR && !r.lost && (r.rintsts & B2L_SD_INT_DCRC));
    assert(!memcmp(buffer, copy + 20 * 512, 8192) && m.stops == 1 && m.ctrl_resets == 1 && m.clock_updates == 1);
    assert(m.reg[B2L_SD_CLKENA / 4] == 1 && m.reg[B2L_SD_CLKSEL_WIDE / 4] == (3U << 24 | 2U << 16 | 3U));
    /* A single-block failure leaves the card idle: the stop is refused,
     * the refusal is discarded and the retry still runs. */
    m.crc_at = 10; m.crc_times = 1;
    assert(!b2l_sd_transfer(&io, 0, 5, 1, buffer, 3, &r) && r.attempts == 2 && !memcmp(buffer, copy + 5 * 512, 512));
    /* Every attempt fails: bounded, reported, card still usable. */
    m.crc_at = 3; m.crc_times = 99;
    assert(b2l_sd_transfer(&io, 0, 0, 4, buffer, 3, &r) == B2L_SD_IO_ERROR && r.attempts == 3 && !r.lost);
    m.crc_times = 0; assert(!b2l_sd_transfer(&io, 0, 0, 4, buffer, 3, &r) && r.attempts == 1 && !r.error);
    /* Corrupted write, then a clean rewrite of the same blocks. */
    for (size_t i = 0; i < sizeof(buffer); i++) buffer[i] = (unsigned char)(i * 7 + 1);
    m.crc_at = 100; m.crc_times = 1;
    assert(!b2l_sd_transfer(&io, 1, 40, 16, buffer, 3, &r) && r.attempts == 2 && !r.lost);
    assert(!memcmp(m.image + 40 * 512, buffer, 8192) && !memcmp(m.image + 56 * 512, copy + 56 * 512, 512));
    m.program_error_times = 1;
    assert(!b2l_sd_transfer(&io, 1, 60, 2, buffer, 3, &r) && r.attempts == 2 && r.error == B2L_SD_CARD_ERROR);
    /* The controller refuses a command: nothing reached the card. */
    m.hle_times = 1;
    assert(!b2l_sd_transfer(&io, 0, 20, 2, buffer, 3, &r) && r.attempts == 2 && r.error == B2L_SD_IO_ERROR);
    /* Fewer bytes than asked. */
    m.short_data = 1;
    assert(b2l_sd_transfer(&io, 0, 20, 8, buffer, 2, &r) == B2L_SD_IO_ERROR && r.attempts == 2 && !r.lost);
    m.short_data = 0;
    /* Out of range is not retried into something else. */
    assert(b2l_sd_transfer(&io, 0, BLOCKS, 1, buffer, 3, &r) == B2L_SD_CARD_ERROR && r.attempts == 3 && !r.lost);
    assert(b2l_sd_transfer(&io, 0, 0, 0, buffer, 3, &r) == B2L_SD_BAD_ARGUMENT && r.attempts == 1 && !r.error);
    /* The card is gone: one attempt, recovery fails, caller must stop. */
    m.gone = 1;
    assert(b2l_sd_transfer(&io, 0, 0, 1, buffer, 3, &r) == B2L_SD_NO_RESPONSE && r.attempts == 1 && r.lost);
    /* A reset bit that never clears: the controller cannot be trusted. */
    fresh(8); assert(!b2l_sd_inherit(&io)); m.reset_stuck = 1;
    assert(b2l_sd_transfer(&io, 0, 0, 4, buffer, 3, &r) == B2L_SD_TIMEOUT && r.attempts == 1 && r.lost == B2L_SD_TIMEOUT);
    /* A card that never leaves busy after a write. */
    fresh(8); assert(!b2l_sd_inherit(&io)); m.busy_after_write = 1U << 30;
    assert(b2l_sd_transfer(&io, 1, 0, 1, buffer, 3, &r) == B2L_SD_TIMEOUT && r.lost);
}

static void handoff_tests(void)
{
    struct b2l_sd_handoff h = { .block_count = 124735488ULL, .block_size = 512, .version = 1 };
    assert(sizeof(h) == 16 && b2l_sd_handoff_valid(&h));
    h.block_size = 4096; assert(!b2l_sd_handoff_valid(&h)); h.block_size = 512;
    h.version = 2; assert(!b2l_sd_handoff_valid(&h)); h.version = 1;
    /* 4 GiB and below could be a byte-addressed card. */
    h.block_count = 8388608ULL; assert(!b2l_sd_handoff_valid(&h));
    h.block_count = 8388609ULL; assert(b2l_sd_handoff_valid(&h));
    h.block_count = 4294967296ULL; assert(b2l_sd_handoff_valid(&h));
    h.block_count = 4294967297ULL; assert(!b2l_sd_handoff_valid(&h));
    assert(!b2l_sd_handoff_valid(NULL));
}

int main(void)
{
    inherit_tests();
    uhs_inherit_tests();
    for (sleeping = 0; sleeping < 2; sleeping++) {
        for (unsigned item = 4; item <= 8; item += 4)
            for (int trickle = 0; trickle < 2; trickle++)
                for (int latch = 0; latch < 2; latch++) {
                    dma_read_tests(item, trickle, latch);
                    dma_write_tests(item, trickle, latch);
                }
        dma_fault_tests();
        dma_threshold_tests();
    }
    assert(long_sleeps && short_sleeps);
    /* An unknown card clock: only the short steps. */
    sleeping = 0; fresh(8); io.sleep = mock_sleep; io.poll_ticks = 44;
    assert(!b2l_sd_inherit(&io)); dma_on(131072); long_sleeps = 0;
    { static unsigned char out[65536];
      assert(!b2l_sd_dma_read_blocks(&io, 5, 128, out) && !memcmp(out, m.image + 5 * 512, 65536) && !long_sleeps); }
    for (unsigned item = 4; item <= 8; item += 4) {
        for (int trickle = 0; trickle < 2; trickle++) {
            read_tests(item, trickle);
            write_tests(item, trickle);
        }
    }
    recovery_tests();
    handoff_tests();
    puts("SD host takeover (HS and UHS), PIO and IDMAC read/write, cache maintenance, status, retry and recovery tests passed");
    return 0;
}
