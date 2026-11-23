/* SPDX-License-Identifier: BSD-2-Clause */
/* DesignWare mobile storage host data path for an SD card that firmware has
 * already identified, selected and clocked. Polled programmed I/O through the
 * FIFO: no interrupts, no IDMAC, no clock, voltage or bus-width changes, and
 * no command that needs the card's relative address.
 *
 * Only block-addressed cards (SDHC/SDXC) are supported. The caller owns the
 * mapping, the bounds and the retry policy. */
#ifndef B2L_SD_PROTOCOL_H
#define B2L_SD_PROTOCOL_H
#ifdef KERNEL
#include <sys/types.h>
#include <string.h>
#else
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#endif

#define B2L_SD_BLOCK_SIZE 512U
#define B2L_SD_FIFO_DEPTH 64U

enum {
    B2L_SD_OK = 0,
    B2L_SD_BAD_ARGUMENT,
    B2L_SD_UNSUPPORTED,
    B2L_SD_BUSY,
    B2L_SD_TIMEOUT,
    B2L_SD_NO_RESPONSE,
    B2L_SD_IO_ERROR,
    B2L_SD_CARD_ERROR
};

/* Controller registers. */
#define B2L_SD_CTRL 0x00U
#define B2L_SD_PWREN 0x04U
#define B2L_SD_CLKENA 0x10U
#define B2L_SD_TMOUT 0x14U
#define B2L_SD_CTYPE 0x18U
#define B2L_SD_BLKSIZ 0x1cU
#define B2L_SD_BYTCNT 0x20U
#define B2L_SD_INTMSK 0x24U
#define B2L_SD_CMDARG 0x28U
#define B2L_SD_CMD 0x2cU
#define B2L_SD_RESP0 0x30U
#define B2L_SD_RINTSTS 0x44U
#define B2L_SD_STATUS 0x48U
#define B2L_SD_VERID 0x6cU
#define B2L_SD_HCON 0x70U
#define B2L_SD_CLKSEL_NARROW 0x9cU
#define B2L_SD_CLKSEL_WIDE 0xa8U
#define B2L_SD_FIFO 0x200U

#define B2L_SD_CTRL_RESET (1U << 0)
#define B2L_SD_CTRL_FIFO_RESET (1U << 1)
#define B2L_SD_CTRL_DMA_RESET (1U << 2)
#define B2L_SD_CTRL_INT_ENABLE (1U << 4)
#define B2L_SD_CTRL_DMA_ENABLE (1U << 5)
#define B2L_SD_CTRL_IDMAC (1U << 25)

#define B2L_SD_CMD_RESPONSE (1U << 6)
#define B2L_SD_CMD_CRC (1U << 8)
#define B2L_SD_CMD_DATA (1U << 9)
#define B2L_SD_CMD_WRITE (1U << 10)
#define B2L_SD_CMD_AUTO_STOP (1U << 12)
#define B2L_SD_CMD_WAIT_DATA (1U << 13)
#define B2L_SD_CMD_STOP (1U << 14)
#define B2L_SD_CMD_CLOCK_ONLY (1U << 21)
#define B2L_SD_CMD_HOLD (1U << 29)
#define B2L_SD_CMD_START (1U << 31)
#define B2L_SD_CMD_R1 (B2L_SD_CMD_RESPONSE | B2L_SD_CMD_CRC)

#define B2L_SD_INT_RE (1U << 1)
#define B2L_SD_INT_CDONE (1U << 2)
#define B2L_SD_INT_DTO (1U << 3)
#define B2L_SD_INT_RCRC (1U << 6)
#define B2L_SD_INT_DCRC (1U << 7)
#define B2L_SD_INT_RTO (1U << 8)
#define B2L_SD_INT_DRTO (1U << 9)
#define B2L_SD_INT_HTO (1U << 10)
#define B2L_SD_INT_FRUN (1U << 11)
#define B2L_SD_INT_HLE (1U << 12)
#define B2L_SD_INT_SBE (1U << 13)
#define B2L_SD_INT_ACD (1U << 14)
#define B2L_SD_INT_EBE (1U << 15)
#define B2L_SD_INT_DATA_ERROR (B2L_SD_INT_DCRC | B2L_SD_INT_DRTO | B2L_SD_INT_HTO | \
    B2L_SD_INT_FRUN | B2L_SD_INT_HLE | B2L_SD_INT_SBE | B2L_SD_INT_EBE)

#define B2L_SD_STATUS_BUSY (1U << 9)
#define B2L_SD_STATUS_FIFO(x) (((x) >> 17) & 0x1fffU)

/* Card status (R1). Every error bit of the physical layer specification;
 * the reserved, application and status-only bits are left out. */
#define B2L_SD_R1_ERRORS 0xfdf98008U
#define B2L_SD_R1_ILLEGAL (1U << 22)
#define B2L_SD_R1_READY (1U << 8)
#define B2L_SD_R1_STATE(x) (((x) >> 9) & 15U)
#define B2L_SD_STATE_TRAN 4U

struct b2l_sd_io {
    void *context;
    uint32_t (*read)(void *context, uint32_t offset);
    void (*write)(void *context, uint32_t offset, uint32_t value);
    uint64_t (*clock)(void *context);
    void (*pause)(void *context);
    /* Command completion; data progress (restarts on every FIFO item moved);
     * card busy after a write or a stop. */
    uint64_t command_ticks, data_ticks, busy_ticks;
    /* Set by b2l_sd_inherit. */
    uint32_t fifo_words, clksel;
    /* Kept for the caller's error report. */
    uint32_t last_rintsts, last_status, last_response;
};

static inline uint32_t b2l_sd_rd(struct b2l_sd_io *io, uint32_t offset)
{ return io->read(io->context, offset); }
static inline void b2l_sd_wr(struct b2l_sd_io *io, uint32_t offset, uint32_t value)
{ io->write(io->context, offset, value); }

/* Wait until (register & mask) == want. */
static inline int b2l_sd_wait(struct b2l_sd_io *io, uint32_t offset, uint32_t mask,
    uint32_t want, uint64_t ticks)
{
    uint64_t start = io->clock(io->context);
    for (;;) {
        if ((b2l_sd_rd(io, offset) & mask) == want) return B2L_SD_OK;
        if (io->clock(io->context) - start >= ticks) return B2L_SD_TIMEOUT;
        io->pause(io->context);
    }
}

static inline int b2l_sd_idle(struct b2l_sd_io *io)
{
    int error = b2l_sd_wait(io, B2L_SD_STATUS, B2L_SD_STATUS_BUSY, 0, io->busy_ticks);
    if (error) io->last_status = b2l_sd_rd(io, B2L_SD_STATUS);
    return error;
}

/* The Exynos wrapper wants its sample selection parked while a block of the
 * controller is reset. The firmware driver that brought the card up does the
 * same; the timing value itself is put back untouched. */
static inline int b2l_sd_reset(struct b2l_sd_io *io, uint32_t bits)
{
    uint32_t clksel = b2l_sd_rd(io, io->clksel);
    b2l_sd_wr(io, io->clksel, clksel & ~((3U << 6) | 7U));
    b2l_sd_wr(io, B2L_SD_CTRL, b2l_sd_rd(io, B2L_SD_CTRL) | bits);
    int error = b2l_sd_wait(io, B2L_SD_CTRL, bits, 0, io->command_ticks);
    b2l_sd_wr(io, io->clksel, clksel);
    return error;
}

/* One command without the card's address. flags carries the index. */
static inline int b2l_sd_command(struct b2l_sd_io *io, uint32_t flags, uint32_t argument,
    uint32_t *response)
{
    uint32_t raw;
    uint64_t start;
    if (b2l_sd_rd(io, B2L_SD_CMD) & B2L_SD_CMD_START) return B2L_SD_BUSY;
    b2l_sd_wr(io, B2L_SD_RINTSTS, 0xffffffffU);
    b2l_sd_wr(io, B2L_SD_CMDARG, argument);
    b2l_sd_wr(io, B2L_SD_CMD, flags | B2L_SD_CMD_START | B2L_SD_CMD_HOLD);
    start = io->clock(io->context);
    for (;;) {
        raw = b2l_sd_rd(io, B2L_SD_RINTSTS);
        if (raw & (B2L_SD_INT_CDONE | B2L_SD_INT_HLE)) break;
        if (io->clock(io->context) - start >= io->command_ticks) {
            io->last_rintsts = raw;
            return B2L_SD_TIMEOUT;
        }
        io->pause(io->context);
    }
    io->last_rintsts = raw;
    /* The controller refused the register write: nothing reached the card. */
    if (raw & B2L_SD_INT_HLE) return B2L_SD_IO_ERROR;
    if (raw & B2L_SD_INT_RTO) return B2L_SD_NO_RESPONSE;
    if (raw & (B2L_SD_INT_RCRC | B2L_SD_INT_RE)) return B2L_SD_IO_ERROR;
    if (flags & B2L_SD_CMD_RESPONSE) {
        io->last_response = b2l_sd_rd(io, B2L_SD_RESP0);
        if (response) *response = io->last_response;
    }
    return B2L_SD_OK;
}

/* SET_BLOCKLEN(512) is the status query: it needs no relative address, is
 * valid in the transfer state, changes nothing on a block-addressed card and
 * returns R1. Sticky error bits are reported once and then cleared. */
static inline int b2l_sd_status(struct b2l_sd_io *io, uint32_t *status)
{
    return b2l_sd_command(io, 16U | B2L_SD_CMD_R1 | B2L_SD_CMD_WAIT_DATA,
        B2L_SD_BLOCK_SIZE, status);
}

/* Clean, selected, idle and ready for the next data command. A card may
 * release the busy line a moment before it reports the transfer state again,
 * so a card that is still finishing (data, receive or programming state, or
 * not yet ready) is asked again until the busy deadline. An error bit, or any
 * other state, is final. */
static inline int b2l_sd_check(struct b2l_sd_io *io)
{
    uint64_t start = io->clock(io->context);
    for (;;) {
        uint32_t status = 0, state;
        int error = b2l_sd_idle(io);
        if (!error) error = b2l_sd_status(io, &status);
        if (error) return error;
        state = B2L_SD_R1_STATE(status);
        if ((status & B2L_SD_R1_ERRORS) || state < B2L_SD_STATE_TRAN || state > 7U) return B2L_SD_CARD_ERROR;
        if (state == B2L_SD_STATE_TRAN && (status & B2L_SD_R1_READY)) return B2L_SD_OK;
        if (io->clock(io->context) - start >= io->busy_ticks) return B2L_SD_TIMEOUT;
        io->pause(io->context);
    }
}

/* Take the controller over exactly as firmware left it. Nothing is
 * reprogrammed except what polling needs: interrupts masked, pending status
 * cleared, the longest data timeout. Anything unexpected is refused. */
static inline int b2l_sd_inherit(struct b2l_sd_io *io)
{
    uint32_t hcon, ctrl;
    if (!io || !io->read || !io->write || !io->clock || !io->pause ||
        !io->command_ticks || !io->data_ticks || !io->busy_ticks) return B2L_SD_BAD_ARGUMENT;
    /* The FIFO sits at 0x200 from core version 2.40a on. */
    if ((b2l_sd_rd(io, B2L_SD_VERID) & 0xffffU) < 0x240aU) return B2L_SD_UNSUPPORTED;
    hcon = b2l_sd_rd(io, B2L_SD_HCON);
    switch ((hcon >> 7) & 7U) {
    case 1: io->fifo_words = 1; break;
    /* A 64-bit FIFO item is moved as two 32-bit accesses. */
    case 2: io->fifo_words = 2; break;
    default: return B2L_SD_UNSUPPORTED;
    }
    io->clksel = (hcon >> 27) & 1U ? B2L_SD_CLKSEL_WIDE : B2L_SD_CLKSEL_NARROW;
    ctrl = b2l_sd_rd(io, B2L_SD_CTRL);
    if (ctrl & (B2L_SD_CTRL_RESET | B2L_SD_CTRL_FIFO_RESET | B2L_SD_CTRL_DMA_RESET |
        B2L_SD_CTRL_DMA_ENABLE | B2L_SD_CTRL_IDMAC)) return B2L_SD_BUSY;
    if (b2l_sd_rd(io, B2L_SD_CMD) & B2L_SD_CMD_START) return B2L_SD_BUSY;
    /* Slot power and card clock on, one or four data lines (not eMMC's eight). */
    if (!(b2l_sd_rd(io, B2L_SD_PWREN) & 1U) || !(b2l_sd_rd(io, B2L_SD_CLKENA) & 1U) ||
        (b2l_sd_rd(io, B2L_SD_CTYPE) & ~1U)) return B2L_SD_UNSUPPORTED;
    b2l_sd_wr(io, B2L_SD_INTMSK, 0);
    b2l_sd_wr(io, B2L_SD_CTRL, ctrl & ~B2L_SD_CTRL_INT_ENABLE);
    b2l_sd_wr(io, B2L_SD_RINTSTS, 0xffffffffU);
    b2l_sd_wr(io, B2L_SD_TMOUT, 0xffffffffU);
    return b2l_sd_check(io);
}

static inline int b2l_sd_data_error(struct b2l_sd_io *io, uint32_t raw)
{
    io->last_rintsts = raw;
    io->last_status = b2l_sd_rd(io, B2L_SD_STATUS);
    return raw & (B2L_SD_INT_DRTO | B2L_SD_INT_HTO) ? B2L_SD_TIMEOUT : B2L_SD_IO_ERROR;
}

/* Data-transfer-over, then the automatic stop of an open-ended transfer.
 * Error bits count up to and including the sample that shows the data phase
 * over; the stop and the busy period that follow are watched separately. */
static inline int b2l_sd_finish(struct b2l_sd_io *io, int stop)
{
    uint64_t start = io->clock(io->context);
    int over = 0;
    for (;;) {
        uint32_t raw = b2l_sd_rd(io, B2L_SD_RINTSTS);
        if (!over) {
            if (raw & B2L_SD_INT_DATA_ERROR) return b2l_sd_data_error(io, raw);
            over = (raw & B2L_SD_INT_DTO) != 0;
        }
        if (over && (!stop || (raw & B2L_SD_INT_ACD))) return B2L_SD_OK;
        if (io->clock(io->context) - start >= io->data_ticks) {
            (void)b2l_sd_data_error(io, raw);
            return B2L_SD_TIMEOUT;
        }
        io->pause(io->context);
    }
}

static inline int b2l_sd_begin(struct b2l_sd_io *io, uint32_t index, uint32_t lba,
    uint32_t blocks, uint32_t extra)
{
    uint32_t status = 0;
    int error = b2l_sd_idle(io);
    if (!error) error = b2l_sd_reset(io, B2L_SD_CTRL_FIFO_RESET);
    if (error) return error;
    b2l_sd_wr(io, B2L_SD_BLKSIZ, B2L_SD_BLOCK_SIZE);
    b2l_sd_wr(io, B2L_SD_BYTCNT, blocks * B2L_SD_BLOCK_SIZE);
    error = b2l_sd_command(io, index | B2L_SD_CMD_R1 | B2L_SD_CMD_DATA | B2L_SD_CMD_WAIT_DATA |
        extra | (blocks > 1 ? B2L_SD_CMD_AUTO_STOP : 0), lba, &status);
    if (error) return error;
    return status & B2L_SD_R1_ERRORS ? B2L_SD_CARD_ERROR : B2L_SD_OK;
}

/* blocks * 512 must fit the caller's transfer ceiling; lba is a block number. */
static inline int b2l_sd_read_blocks(struct b2l_sd_io *io, uint32_t lba, uint32_t blocks, void *out)
{
    unsigned char *p = out;
    uint32_t item = io->fifo_words * 4U, remaining;
    uint64_t start;
    int error;
    if (!out || !blocks || blocks > 0x00ffffffU / B2L_SD_BLOCK_SIZE) return B2L_SD_BAD_ARGUMENT;
    error = b2l_sd_begin(io, blocks > 1 ? 18U : 17U, lba, blocks, 0);
    if (error) return error;
    remaining = blocks * B2L_SD_BLOCK_SIZE / item;
    start = io->clock(io->context);
    while (remaining) {
        uint32_t raw = b2l_sd_rd(io, B2L_SD_RINTSTS);
        uint32_t ready = B2L_SD_STATUS_FIFO(b2l_sd_rd(io, B2L_SD_STATUS));
        if (raw & B2L_SD_INT_DATA_ERROR) return b2l_sd_data_error(io, raw);
        if (!ready) {
            /* Over with items still owed: the card sent too little. */
            if (raw & B2L_SD_INT_DTO) return b2l_sd_data_error(io, raw);
            if (io->clock(io->context) - start >= io->data_ticks) {
                (void)b2l_sd_data_error(io, raw);
                return B2L_SD_TIMEOUT;
            }
            io->pause(io->context);
            continue;
        }
        if (ready > remaining) ready = remaining;
        for (uint32_t i = 0; i < ready; i++) {
            for (uint32_t word = 0; word < io->fifo_words; word++) {
                uint32_t value = b2l_sd_rd(io, B2L_SD_FIFO + word * 4U);
                memcpy(p, &value, 4);
                p += 4;
            }
        }
        remaining -= ready;
        start = io->clock(io->context);
    }
    return b2l_sd_finish(io, blocks > 1);
}

/* Returns only after the card has finished programming and reported a clean
 * status, so a successful write is on the medium (no volatile cache is ever
 * enabled on the card). */
static inline int b2l_sd_write_blocks(struct b2l_sd_io *io, uint32_t lba, uint32_t blocks,
    const void *in)
{
    const unsigned char *p = in;
    uint32_t item = io->fifo_words * 4U, remaining;
    uint64_t start;
    int error;
    if (!in || !blocks || blocks > 0x00ffffffU / B2L_SD_BLOCK_SIZE) return B2L_SD_BAD_ARGUMENT;
    error = b2l_sd_begin(io, blocks > 1 ? 25U : 24U, lba, blocks, B2L_SD_CMD_WRITE);
    if (error) return error;
    remaining = blocks * B2L_SD_BLOCK_SIZE / item;
    start = io->clock(io->context);
    while (remaining) {
        uint32_t raw = b2l_sd_rd(io, B2L_SD_RINTSTS);
        uint32_t used = B2L_SD_STATUS_FIFO(b2l_sd_rd(io, B2L_SD_STATUS));
        uint32_t room = used < B2L_SD_FIFO_DEPTH ? B2L_SD_FIFO_DEPTH - used : 0;
        if (raw & B2L_SD_INT_DATA_ERROR) return b2l_sd_data_error(io, raw);
        if (!room) {
            if (io->clock(io->context) - start >= io->data_ticks) {
                (void)b2l_sd_data_error(io, raw);
                return B2L_SD_TIMEOUT;
            }
            io->pause(io->context);
            continue;
        }
        if (room > remaining) room = remaining;
        for (uint32_t i = 0; i < room; i++) {
            for (uint32_t word = 0; word < io->fifo_words; word++) {
                uint32_t value;
                memcpy(&value, p, 4);
                b2l_sd_wr(io, B2L_SD_FIFO + word * 4U, value);
                p += 4;
            }
        }
        remaining -= room;
        start = io->clock(io->context);
    }
    error = b2l_sd_finish(io, blocks > 1);
    if (!error) error = b2l_sd_check(io);
    return error;
}

/* After a failed transfer: empty the FIFO, restart the controller's state
 * machines and re-latch its clock enable, pull the card out of a data state
 * with a stop, then demand a clean transfer state. A card that was already
 * idle answers the stop with silence or an illegal-command flag; both are
 * expected and the first status read discards them. */
static inline int b2l_sd_recover(struct b2l_sd_io *io)
{
    uint32_t clkena = b2l_sd_rd(io, B2L_SD_CLKENA), status = 0;
    int error = b2l_sd_reset(io, B2L_SD_CTRL_FIFO_RESET);
    if (!error) error = b2l_sd_reset(io, B2L_SD_CTRL_RESET);
    if (error) return error;
    b2l_sd_wr(io, B2L_SD_RINTSTS, 0xffffffffU);
    b2l_sd_wr(io, B2L_SD_CLKENA, clkena);
    b2l_sd_wr(io, B2L_SD_CMDARG, 0);
    b2l_sd_wr(io, B2L_SD_CMD, B2L_SD_CMD_START | B2L_SD_CMD_CLOCK_ONLY | B2L_SD_CMD_WAIT_DATA);
    error = b2l_sd_wait(io, B2L_SD_CMD, B2L_SD_CMD_START, 0, io->command_ticks);
    if (error) return error;
    error = b2l_sd_command(io, 12U | B2L_SD_CMD_R1 | B2L_SD_CMD_STOP, 0, NULL);
    if (error && error != B2L_SD_NO_RESPONSE && error != B2L_SD_IO_ERROR) return error;
    error = b2l_sd_idle(io);
    if (!error) error = b2l_sd_status(io, &status);
    if (error) return error;
    return b2l_sd_check(io);
}

struct b2l_sd_result {
    unsigned attempts;      /* transfers started */
    int error;              /* first transfer error, 0 if none */
    int lost;               /* recovery error: the card must not be used again */
    uint32_t rintsts, status, response; /* at the first transfer error */
};

/* A failed transfer is repeated only after the card is back in a clean
 * transfer state; rewriting the same blocks is harmless. Returns the last
 * transfer error. result->lost tells the caller to stop using the card. */
static inline int b2l_sd_transfer(struct b2l_sd_io *io, int write, uint32_t lba, uint32_t blocks,
    void *in_out, unsigned attempts, struct b2l_sd_result *result)
{
    int error = B2L_SD_BAD_ARGUMENT;
    memset(result, 0, sizeof(*result));
    while (result->attempts < attempts) {
        result->attempts++;
        error = write ? b2l_sd_write_blocks(io, lba, blocks, in_out) :
            b2l_sd_read_blocks(io, lba, blocks, in_out);
        if (!error || error == B2L_SD_BAD_ARGUMENT) break;
        if (!result->error) {
            result->error = error;
            result->rintsts = io->last_rintsts;
            result->status = io->last_status;
            result->response = io->last_response;
        }
        result->lost = b2l_sd_recover(io);
        if (result->lost) break;
    }
    return error;
}
#endif
