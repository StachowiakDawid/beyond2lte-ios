/* SPDX-License-Identifier: BSD-2-Clause */
/* The real SD data path (b2l_sd_protocol.h) against a model of the DesignWare
 * host and a block-addressed card. The model is synthetic: no register dump,
 * card identity or sector content comes from a device. It encodes the
 * controller behaviour the data path relies on, so it shows that the code is
 * consistent with those assumptions, not that the hardware agrees. */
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
} m;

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
        m.auto_stop = multi; m.half_word = 0;
        break;
    }
    default:
        assert(!"unexpected command index");
    }
}

/* Time passes on the bus between two polls of either status register. */
static void tick(void)
{
    m.phase ^= 1;
    if (m.trickle && !m.phase) return;
    if (m.state == SENDING && m.arrived < m.total) {
        /* Data arrives a FIFO at a time at most. */
        uint32_t end = m.short_data ? m.total / 2 : m.total;
        uint32_t n = end - m.arrived, room = B2L_SD_FIFO_DEPTH - m.level;
        if (m.trickle && n > 5) n = 5;
        if (n > room) n = room;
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
    if (offset == B2L_SD_FIFO || offset == B2L_SD_FIFO + 4) {
        uint32_t value;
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
        if (value & B2L_SD_CTRL_FIFO_RESET) { m.fifo_resets++; m.level = 0; m.half_word = 0; }
        if (value & B2L_SD_CTRL_RESET) m.ctrl_resets++;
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
    case B2L_SD_FIFO: case B2L_SD_FIFO + 4:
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
         * width, voltage, power or DMA register. */
        assert(!"unexpected register write");
    }
}
static uint64_t mock_clock(void *context) { (void)context; return ++m.now; }
static void mock_pause(void *context) { (void)context; m.now += 10; }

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
    m.busy_after_write = 3;
    for (size_t i = 0; i < sizeof(m.image); i++) m.image[i] = (unsigned char)(i * 31 + i / 512);
    io = (struct b2l_sd_io){ .read = mock_read, .write = mock_write, .clock = mock_clock,
        .pause = mock_pause, .command_ticks = 1000, .data_ticks = 5000, .busy_ticks = 10000 };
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
    for (unsigned item = 4; item <= 8; item += 4) {
        for (int trickle = 0; trickle < 2; trickle++) {
            read_tests(item, trickle);
            write_tests(item, trickle);
        }
    }
    recovery_tests();
    handoff_tests();
    puts("SD host takeover, PIO read/write, status, retry and recovery tests passed");
    return 0;
}
