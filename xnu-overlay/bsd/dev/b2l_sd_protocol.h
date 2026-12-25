/* SPDX-License-Identifier: BSD-2-Clause */
/* DesignWare mobile storage host data path for an SD card that firmware has
 * already identified, selected and clocked, in any of the modes the firmware
 * reaches (default or high speed at 3.3 V, UHS-I SDR50 or SDR104 at 1.8 V).
 * Polled, no interrupts, no clock, voltage, timing or bus-width changes, and
 * no command that needs the card's relative address. Data moves either by
 * programmed I/O through the FIFO or, when the caller supplies a descriptor
 * ring and a bounce buffer in physically contiguous memory, by the internal
 * DMA controller (IDMAC, 64-bit descriptors) with explicit cache maintenance.
 * The engine gets its own FIFO thresholds for the length of a transfer (the
 * firmware's are for programmed I/O); see "Internal DMA" below.
 *
 * Only block-addressed cards (SDHC/SDXC) are supported. The caller owns the
 * mapping, the DMA memory, the bounds and the retry policy. */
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
    B2L_SD_CARD_ERROR,
    /* The IDMAC failed (bus error, or the data phase did not complete while
     * the engine moved the data). Retried by programmed I/O. */
    B2L_SD_DMA_ERROR
};

/* Controller registers. */
#define B2L_SD_CTRL 0x00U
#define B2L_SD_PWREN 0x04U
#define B2L_SD_CLKDIV 0x08U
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
#define B2L_SD_FIFOTH 0x4cU
#define B2L_SD_TCBCNT 0x5cU     /* bytes moved between the card and the FIFO */
#define B2L_SD_TBBCNT 0x60U     /* bytes moved between the FIFO and the host */
#define B2L_SD_VERID 0x6cU
#define B2L_SD_HCON 0x70U
#define B2L_SD_UHS_REG 0x74U
#define B2L_SD_BMOD 0x80U
#define B2L_SD_PLDMND 0x84U
/* IDMAC registers of the 64-bit address configuration (HCON bit 27). */
#define B2L_SD_DBADDRL 0x88U
#define B2L_SD_DBADDRU 0x8cU
#define B2L_SD_IDSTS 0x90U
#define B2L_SD_IDINTEN 0x94U
#define B2L_SD_DSCADDRL 0x98U   /* descriptor the engine is at */
#define B2L_SD_DSCADDRU 0x9cU
#define B2L_SD_BUFADDRL 0xa0U   /* buffer address the engine is at */
#define B2L_SD_BUFADDRU 0xa4U
#define B2L_SD_CLKSEL_NARROW 0x9cU
#define B2L_SD_CLKSEL_WIDE 0xa8U
#define B2L_SD_CDTHRCTL 0x100U
/* Exynos wrapper: HS400 strobe enable, and how the engine's AXI master
 * writes. Linux's dw_mmc-exynos sets the non-blocking bit on every Exynos
 * 5420 and later before it uses the engine. */
#define B2L_SD_AXI_CTRL 0x180U
#define B2L_SD_AXI_NON_BLOCKING_WRITE (1U << 7)
#define B2L_SD_FIFO 0x200U

#define B2L_SD_HCON_ADDR64 (1U << 27)
#define B2L_SD_HCON_DMA_INTERFACE(x) (((x) >> 16) & 3U) /* 0: internal DMA */
#define B2L_SD_UHS_1V8 (1U << 0)
#define B2L_SD_UHS_DDR (1U << 16)
#define B2L_SD_CDTHRCTL_READ (1U << 0)

#define B2L_SD_BMOD_SWRESET (1U << 0)
#define B2L_SD_BMOD_FIXED_BURST (1U << 1)
#define B2L_SD_BMOD_ENABLE (1U << 7)

#define B2L_SD_IDSTS_TI (1U << 0)
#define B2L_SD_IDSTS_RI (1U << 1)
#define B2L_SD_IDSTS_FBE (1U << 2)
#define B2L_SD_IDSTS_DU (1U << 4)
#define B2L_SD_IDSTS_CES (1U << 5)
#define B2L_SD_IDSTS_NIS (1U << 8)
#define B2L_SD_IDSTS_AIS (1U << 9)
#define B2L_SD_IDSTS_CLEAR 0x337U
/* Bus error kind (bits 12:10) and engine state (bits 16:13: 0 idle,
 * 1 suspended, 2 descriptor read, 3 descriptor check, 4 waiting for a read
 * request, 5 waiting for a write request (data from the card), 6 reading
 * memory, 7 writing memory, 8 descriptor close). */
#define B2L_SD_IDSTS_EB(x) (((x) >> 10) & 7U)
#define B2L_SD_IDSTS_FSM(x) (((x) >> 13) & 15U)

/* FIFOTH: transmit watermark, receive watermark, engine burst size code
 * (bursts of 1, 4, 8, 16, 32, 64, 128, 256 FIFO items). */
#define B2L_SD_FIFOTH_VALUE(msize, rx, tx) ((uint32_t)(msize) << 28 | (uint32_t)(rx) << 16 | (uint32_t)(tx))
#define B2L_SD_FIFOTH_MSIZE(x) (((x) >> 28) & 7U)
#define B2L_SD_FIFOTH_RX(x) (((x) >> 16) & 0xfffU)
#define B2L_SD_FIFOTH_TX(x) ((x) & 0xfffU)

/* One 64-bit IDMAC descriptor, chained: at most 4 KiB of data each, as
 * Linux's dw_mmc uses this controller. */
struct b2l_sd_desc {
    uint32_t des0, des1, des2, des3;
    uint32_t buffer_lo, buffer_hi, next_lo, next_hi;
};
#define B2L_SD_DESC_DIC (1U << 1)
#define B2L_SD_DESC_LD (1U << 2)
#define B2L_SD_DESC_FD (1U << 3)
#define B2L_SD_DESC_CH (1U << 4)
#define B2L_SD_DESC_ER (1U << 5)
#define B2L_SD_DESC_OWN (1U << 31)
#define B2L_SD_DESC_BYTES 4096U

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
#define B2L_SD_STATUS_RX_MARK (1U << 0)     /* FIFO above the receive watermark */
#define B2L_SD_STATUS_MC_BUSY (1U << 10)    /* data state machine busy */
#define B2L_SD_STATUS_DMA_ACK (1U << 30)
#define B2L_SD_STATUS_DMA_REQ (1U << 31)

/* Card status (R1). Every error bit of the physical layer specification;
 * the reserved, application and status-only bits are left out. */
#define B2L_SD_R1_ERRORS 0xfdf98008U
#define B2L_SD_R1_ILLEGAL (1U << 22)
#define B2L_SD_R1_READY (1U << 8)
#define B2L_SD_R1_STATE(x) (((x) >> 9) & 15U)
#define B2L_SD_STATE_TRAN 4U

/* Memory for the IDMAC: a descriptor ring and a bounce buffer, both
 * physically contiguous, cacheable on the CPU side and not coherent with the
 * controller. clean writes dirty lines back to the point of coherency; flush
 * does that and invalidates the lines. The controller never sees any other
 * memory: callers' buffers are copied. */
/* Registers at the moment an engine transfer failed, before anything is
 * stopped or reset, for the caller's report. */
struct b2l_sd_dma_dump {
    int valid;
    uint32_t ctrl, bmod, fifoth, cdthrctl, axi, idsts, idinten, rintsts, status;
    uint32_t bytcnt, tcbcnt, tbbcnt;
    uint64_t dbaddr, dscaddr, bufaddr;
    uint32_t descriptors, first_des0, last_des0;
};

/* How the engine is run. The thresholds are the question the first device
 * run left open, so the self-test tries these in order and keeps the first
 * that reads correctly:
 *  LINUX   FIFOTH as Linux's dw_mci_adjust_fifoth computes it for 512-byte
 *          blocks: the largest burst that divides both a block and half the
 *          FIFO, receive watermark one below the burst, so that the engine
 *          empties the FIFO at every block end;
 *  SINGLE  bursts of one item, receive watermark 0: whatever is in the FIFO
 *          is moved, whatever the core counts its watermark in;
 *  NO_READ_THRESHOLD  the Linux thresholds, and the card read threshold off
 *          while the engine reads. Without the threshold a full FIFO stops
 *          the card clock inside a block, which SDR104 does not allow, so
 *          every data error in this mode counts against the engine. */
enum {
    B2L_SD_DMA_LINUX = 0,
    B2L_SD_DMA_SINGLE,
    B2L_SD_DMA_NO_READ_THRESHOLD,
    B2L_SD_DMA_VARIANTS
};

struct b2l_sd_dma {
    struct b2l_sd_desc *ring;
    uint64_t ring_pa;
    uint32_t ring_count;
    unsigned char *buffer;
    uint64_t buffer_pa;
    uint32_t buffer_bytes;      /* a whole number of descriptors' worth */
    void (*clean)(void *context, void *va, size_t bytes);
    void (*flush)(void *context, void *va, size_t bytes);
    /* 0: reads and writes by DMA; 1: reads only (writes by PIO). */
    int reads_only;
    /* B2L_SD_DMA_*; chosen by b2l_sd_dma_probe. */
    int variant;
    /* Kept for the caller's error report. */
    uint32_t last_idsts;
    struct b2l_sd_dma_dump dump;
};

/* Reads from 32 KiB on (0.3 ms on the bus) sleep before they poll. */
#define B2L_SD_SLEEP_BLOCKS 64U
struct b2l_sd_io {
    void *context;
    uint32_t (*read)(void *context, uint32_t offset);
    void (*write)(void *context, uint32_t offset, uint32_t value);
    uint64_t (*clock)(void *context);
    void (*pause)(void *context);
    /* Optional, for reads by DMA: give the CPU away for this many clock ticks
     * (never much longer), instead of asking for the end all the time. A read
     * first sleeps through the time the bus needs at least (block_ticks a
     * block, rounded down; 0: unknown), then asks every poll_ticks. */
    void (*sleep)(void *context, uint64_t ticks);
    uint64_t block_ticks, poll_ticks;
    /* Command completion; data progress (restarts on every FIFO item moved);
     * card busy after a write or a stop. */
    uint64_t command_ticks, data_ticks, busy_ticks;
    /* Set by b2l_sd_inherit. */
    uint32_t fifo_words, clksel, hcon, uhs_reg, cdthrctl;
    /* The firmware's FIFO thresholds (for programmed I/O), put back whenever
     * the engine is stopped. */
    uint32_t fifoth;
    /* NULL: programmed I/O only. */
    struct b2l_sd_dma *dma;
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
    hcon = io->hcon = b2l_sd_rd(io, B2L_SD_HCON);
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
    /* 3.3 V class or 1.8 V (UHS-I SDR50/SDR104) signalling, single data
     * rate. The firmware never selects DDR50; a DDR setting is not ours. */
    io->uhs_reg = b2l_sd_rd(io, B2L_SD_UHS_REG);
    if (io->uhs_reg & B2L_SD_UHS_DDR) return B2L_SD_UNSUPPORTED;
    /* Firmware's card read threshold (set at SDR104), put back after every
     * controller reset. */
    io->cdthrctl = b2l_sd_rd(io, B2L_SD_CDTHRCTL);
    io->fifoth = b2l_sd_rd(io, B2L_SD_FIFOTH);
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
static inline void b2l_sd_dma_stop(struct b2l_sd_io *io);
static inline int b2l_sd_recover(struct b2l_sd_io *io)
{
    uint32_t clkena = b2l_sd_rd(io, B2L_SD_CLKENA), status = 0;
    int error;
    /* With DMA in use the engine is stopped and reset first, so that nothing
     * moves while the FIFO and the controller are reset. */
    if (io->dma) b2l_sd_dma_stop(io);
    error = b2l_sd_reset(io, B2L_SD_CTRL_FIFO_RESET | (io->dma ? B2L_SD_CTRL_DMA_RESET : 0));
    if (!error) error = b2l_sd_reset(io, B2L_SD_CTRL_RESET);
    if (error) return error;
    if (io->cdthrctl && b2l_sd_rd(io, B2L_SD_CDTHRCTL) != io->cdthrctl)
        b2l_sd_wr(io, B2L_SD_CDTHRCTL, io->cdthrctl);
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

/* ---- Internal DMA ------------------------------------------------------
 * The sequence and the register values follow Linux's dw_mmc for this core
 * (dw_mci_submit_data_dma, dw_mci_idmac_start_dma, dw_mci_prepare_desc,
 * dw_mci_idmac_stop_dma), which runs this very controller with the engine:
 * FIFO thresholds for the engine, DMA enable, DMA interface reset and IDMAC
 * software reset, a chain of 4 KiB descriptors written and cleaned to
 * memory, IDMAC selected in CTRL, engine enabled with fixed bursts, a poll
 * demand, then the command. Completion is polled: the data phase over (and
 * the automatic stop of a multi-block transfer), and the engine done with
 * the last descriptor, shown either by its receive or transmit status or by
 * the descriptor handed back (OWN clear) in memory. Linux on this controller
 * (DW_MCI_TYPE_EXYNOS7870: no "-smu" compatible) programs no security unit
 * window, so neither does this; the slot has no IOMMU in front of it.
 *
 * FIFO thresholds. The engine takes a burst of MSIZE items out of the FIFO
 * while it holds more than RX_WMark of them. The firmware's thresholds are
 * for programmed I/O (bursts of 8, watermark 31) and leave items behind at
 * the end of a block. At SDR104 the card read threshold lets the card send
 * the next block only when the FIFO has room for all of it, and the FIFO is
 * exactly one block (64 items of 8 bytes), so what is left behind stops the
 * card clock for good: the first device run ended in a host timeout with the
 * engine waiting for a request (RINTSTS 0x424, IDSTS 0xa000, 8 items in the
 * FIFO). Linux programs bursts of 32 with watermark 31 for 512-byte blocks;
 * b2l_sd_dma_fifoth computes the same. */

/* The controller can use the internal DMA with 64-bit descriptors. */
static inline int b2l_sd_dma_capable(const struct b2l_sd_io *io)
{
    return (io->hcon & B2L_SD_HCON_ADDR64) && B2L_SD_HCON_DMA_INTERFACE(io->hcon) == 0;
}

/* FIFOTH for engine transfers of 512-byte blocks. */
static inline uint32_t b2l_sd_dma_fifoth(const struct b2l_sd_io *io, int variant)
{
    static const uint16_t bursts[] = { 1, 4, 8, 16, 32, 64, 128, 256 };
    uint32_t block_items = B2L_SD_BLOCK_SIZE / (io->fifo_words * 4U);
    uint32_t tx = B2L_SD_FIFO_DEPTH / 2U, rest = B2L_SD_FIFO_DEPTH - tx;
    if (variant == B2L_SD_DMA_SINGLE) return B2L_SD_FIFOTH_VALUE(0, 0, tx);
    for (uint32_t code = 7; code; code--)
        if (!(block_items % bursts[code]) && !(rest % bursts[code]))
            return B2L_SD_FIFOTH_VALUE(code, bursts[code] - 1U, tx);
    return B2L_SD_FIFOTH_VALUE(0, 1, tx);
}

/* Disable the engine and take the controller off it; no reset. The
 * firmware's thresholds are back for programmed I/O. */
static inline void b2l_sd_dma_stop(struct b2l_sd_io *io)
{
    b2l_sd_wr(io, B2L_SD_BMOD, 0);
    b2l_sd_wr(io, B2L_SD_CTRL, b2l_sd_rd(io, B2L_SD_CTRL) &
        ~(B2L_SD_CTRL_DMA_ENABLE | B2L_SD_CTRL_IDMAC | B2L_SD_CTRL_INT_ENABLE));
    b2l_sd_wr(io, B2L_SD_IDINTEN, 0);
    b2l_sd_wr(io, B2L_SD_IDSTS, B2L_SD_IDSTS_CLEAR);
    if (b2l_sd_rd(io, B2L_SD_FIFOTH) != io->fifoth) b2l_sd_wr(io, B2L_SD_FIFOTH, io->fifoth);
    if (b2l_sd_rd(io, B2L_SD_CDTHRCTL) != io->cdthrctl) b2l_sd_wr(io, B2L_SD_CDTHRCTL, io->cdthrctl);
}

/* Descriptors for bytes (a multiple of 512, at most buffer_bytes) of the
 * bounce buffer; returns how many were used. */
static inline uint32_t b2l_sd_dma_chain(struct b2l_sd_dma *dma, uint32_t bytes)
{
    uint32_t count = (bytes + B2L_SD_DESC_BYTES - 1U) / B2L_SD_DESC_BYTES;
    for (uint32_t i = 0; i < count; i++) {
        struct b2l_sd_desc *d = &dma->ring[i];
        uint32_t chunk = bytes - i * B2L_SD_DESC_BYTES;
        uint64_t buffer = dma->buffer_pa + (uint64_t)i * B2L_SD_DESC_BYTES;
        uint64_t next = dma->ring_pa + (uint64_t)(i + 1U) * sizeof(*d);
        if (chunk > B2L_SD_DESC_BYTES) chunk = B2L_SD_DESC_BYTES;
        d->des1 = 0; d->des2 = chunk; d->des3 = 0;
        d->buffer_lo = (uint32_t)buffer; d->buffer_hi = (uint32_t)(buffer >> 32);
        if (i + 1U == count) {
            /* Last: closes the transfer and raises the completion status. */
            d->next_lo = 0; d->next_hi = 0;
            d->des0 = B2L_SD_DESC_OWN | B2L_SD_DESC_LD | B2L_SD_DESC_ER | (i ? 0 : B2L_SD_DESC_FD);
        } else {
            d->next_lo = (uint32_t)next; d->next_hi = (uint32_t)(next >> 32);
            d->des0 = B2L_SD_DESC_OWN | B2L_SD_DESC_CH | B2L_SD_DESC_DIC | (i ? 0 : B2L_SD_DESC_FD);
        }
    }
    return count;
}

/* The engine has handed the last descriptor back (read from memory). */
static inline int b2l_sd_dma_closed(struct b2l_sd_dma *dma, void *context, uint32_t count)
{
    struct b2l_sd_desc *last = &dma->ring[count - 1U];
    dma->flush(context, last, sizeof(*last));
    return !(*(volatile uint32_t *)&last->des0 & B2L_SD_DESC_OWN);
}

/* Everything that tells how far a failed engine transfer got. */
static inline void b2l_sd_dma_snapshot(struct b2l_sd_io *io, uint32_t count)
{
    struct b2l_sd_dma *dma = io->dma;
    struct b2l_sd_dma_dump *d = &dma->dump;
    d->rintsts = b2l_sd_rd(io, B2L_SD_RINTSTS);
    d->status = b2l_sd_rd(io, B2L_SD_STATUS);
    d->idsts = b2l_sd_rd(io, B2L_SD_IDSTS);
    d->ctrl = b2l_sd_rd(io, B2L_SD_CTRL);
    d->bmod = b2l_sd_rd(io, B2L_SD_BMOD);
    d->fifoth = b2l_sd_rd(io, B2L_SD_FIFOTH);
    d->cdthrctl = b2l_sd_rd(io, B2L_SD_CDTHRCTL);
    d->axi = b2l_sd_rd(io, B2L_SD_AXI_CTRL);
    d->idinten = b2l_sd_rd(io, B2L_SD_IDINTEN);
    d->bytcnt = b2l_sd_rd(io, B2L_SD_BYTCNT);
    d->tcbcnt = b2l_sd_rd(io, B2L_SD_TCBCNT);
    d->tbbcnt = b2l_sd_rd(io, B2L_SD_TBBCNT);
    d->dbaddr = (uint64_t)b2l_sd_rd(io, B2L_SD_DBADDRU) << 32 | b2l_sd_rd(io, B2L_SD_DBADDRL);
    d->dscaddr = (uint64_t)b2l_sd_rd(io, B2L_SD_DSCADDRU) << 32 | b2l_sd_rd(io, B2L_SD_DSCADDRL);
    d->bufaddr = (uint64_t)b2l_sd_rd(io, B2L_SD_BUFADDRU) << 32 | b2l_sd_rd(io, B2L_SD_BUFADDRL);
    d->descriptors = count;
    d->first_des0 = d->last_des0 = 0;
    if (count) {
        /* As memory holds them: OWN clear on what the engine closed. */
        dma->flush(io->context, dma->ring, count * sizeof(struct b2l_sd_desc));
        d->first_des0 = *(volatile uint32_t *)&dma->ring[0].des0;
        d->last_des0 = *(volatile uint32_t *)&dma->ring[count - 1U].des0;
    }
    d->valid = 1;
}

/* One DMA data command for blocks starting at lba. Writes take their data
 * from the bounce buffer; reads leave it there, visible to the CPU. */
static inline int b2l_sd_dma_run(struct b2l_sd_io *io, int write, uint32_t lba, uint32_t blocks)
{
    struct b2l_sd_dma *dma = io->dma;
    uint32_t bytes = blocks * B2L_SD_BLOCK_SIZE, count, status = 0;
    uint32_t done_bit = write ? B2L_SD_IDSTS_TI : B2L_SD_IDSTS_RI;
    int stop = blocks > 1, over = 0, stopped = 0, error;
    uint64_t start;
    if (!dma || !blocks || blocks > dma->buffer_bytes / B2L_SD_BLOCK_SIZE ||
        (bytes + B2L_SD_DESC_BYTES - 1U) / B2L_SD_DESC_BYTES > dma->ring_count) return B2L_SD_BAD_ARGUMENT;
    dma->dump.valid = 0;
    error = b2l_sd_idle(io);
    if (error) return error;
    b2l_sd_wr(io, B2L_SD_BLKSIZ, B2L_SD_BLOCK_SIZE);
    b2l_sd_wr(io, B2L_SD_BYTCNT, bytes);
    /* The engine's thresholds; b2l_sd_dma_stop puts the firmware's back. */
    b2l_sd_wr(io, B2L_SD_FIFOTH, b2l_sd_dma_fifoth(io, dma->variant));
    if (!write && dma->variant == B2L_SD_DMA_NO_READ_THRESHOLD && (io->cdthrctl & B2L_SD_CDTHRCTL_READ))
        b2l_sd_wr(io, B2L_SD_CDTHRCTL, 0);
    b2l_sd_wr(io, B2L_SD_CTRL, (b2l_sd_rd(io, B2L_SD_CTRL) & ~B2L_SD_CTRL_INT_ENABLE) | B2L_SD_CTRL_DMA_ENABLE);
    error = b2l_sd_reset(io, B2L_SD_CTRL_FIFO_RESET | B2L_SD_CTRL_DMA_RESET);
    if (!error) {
        b2l_sd_wr(io, B2L_SD_BMOD, B2L_SD_BMOD_SWRESET);
        error = b2l_sd_wait(io, B2L_SD_BMOD, B2L_SD_BMOD_SWRESET, 0, io->command_ticks);
    }
    if (error) { b2l_sd_dma_snapshot(io, 0); b2l_sd_dma_stop(io); return error; }
    count = b2l_sd_dma_chain(dma, bytes);
    dma->clean(io->context, dma->ring, count * sizeof(struct b2l_sd_desc));
    /* Writes: the data is already in the buffer, write it back. Reads: no
     * dirty line may be evicted over what the engine writes. */
    if (write) dma->clean(io->context, dma->buffer, bytes);
    else dma->flush(io->context, dma->buffer, bytes);
    b2l_sd_wr(io, B2L_SD_RINTSTS, 0xffffffffU);
    b2l_sd_wr(io, B2L_SD_IDSTS, B2L_SD_IDSTS_CLEAR);
    /* As Linux; the controller's interrupt output stays off in CTRL. */
    b2l_sd_wr(io, B2L_SD_IDINTEN, B2L_SD_IDSTS_NIS | B2L_SD_IDSTS_RI | B2L_SD_IDSTS_TI);
    b2l_sd_wr(io, B2L_SD_DBADDRL, (uint32_t)dma->ring_pa);
    b2l_sd_wr(io, B2L_SD_DBADDRU, (uint32_t)(dma->ring_pa >> 32));
    b2l_sd_wr(io, B2L_SD_CTRL, b2l_sd_rd(io, B2L_SD_CTRL) | B2L_SD_CTRL_IDMAC);
    b2l_sd_wr(io, B2L_SD_BMOD, B2L_SD_BMOD_ENABLE | B2L_SD_BMOD_FIXED_BURST);
    b2l_sd_wr(io, B2L_SD_PLDMND, 1);
    error = b2l_sd_command(io, (write ? (stop ? 25U : 24U) : (stop ? 18U : 17U)) | B2L_SD_CMD_R1 |
        B2L_SD_CMD_DATA | B2L_SD_CMD_WAIT_DATA | (write ? B2L_SD_CMD_WRITE : 0) |
        (stop ? B2L_SD_CMD_AUTO_STOP : 0), lba, &status);
    if (!error && (status & B2L_SD_R1_ERRORS)) error = B2L_SD_CARD_ERROR;
    if (error) {
        dma->last_idsts = b2l_sd_rd(io, B2L_SD_IDSTS);
        b2l_sd_dma_snapshot(io, count);
        b2l_sd_dma_stop(io);
        return error;
    }
    start = io->clock(io->context);
    /* An eighth less than the least it can take: a timer may be that late. */
    if (!write && io->sleep && blocks >= B2L_SD_SLEEP_BLOCKS && io->block_ticks) {
        uint64_t least = blocks * io->block_ticks;
        io->sleep(io->context, least - least / 8);
    }
    for (;;) {
        uint32_t raw = b2l_sd_rd(io, B2L_SD_RINTSTS), idsts = b2l_sd_rd(io, B2L_SD_IDSTS);
        dma->last_idsts = idsts;
        if (!over) {
            if (raw & B2L_SD_INT_DATA_ERROR) {
                error = b2l_sd_data_error(io, raw);
                /* Starved or overrun while the engine had the FIFO: the
                 * engine's failure, not the card's. */
                if ((raw & (B2L_SD_INT_HTO | B2L_SD_INT_FRUN)) ||
                    (!write && dma->variant == B2L_SD_DMA_NO_READ_THRESHOLD)) error = B2L_SD_DMA_ERROR;
                break;
            }
            over = (raw & B2L_SD_INT_DTO) != 0;
        }
        if (idsts & B2L_SD_IDSTS_FBE) {
            io->last_rintsts = raw;
            io->last_status = b2l_sd_rd(io, B2L_SD_STATUS);
            error = B2L_SD_DMA_ERROR;
            break;
        }
        if (stop && (raw & B2L_SD_INT_ACD)) stopped = 1;
        if (over && (!stop || stopped) &&
            ((idsts & done_bit) || b2l_sd_dma_closed(dma, io->context, count))) break;
        if (io->clock(io->context) - start >= io->data_ticks) {
            (void)b2l_sd_data_error(io, raw);
            /* Over on the bus but not in memory, or never over while the
             * engine moved the data: either way the engine is suspect. */
            error = B2L_SD_DMA_ERROR;
            break;
        }
        if (!write && io->sleep) io->sleep(io->context, io->poll_ticks);
        else io->pause(io->context);
    }
    if (error) b2l_sd_dma_snapshot(io, count);
    b2l_sd_dma_stop(io);
    if (error) return error;
    /* The lines were flushed before the transfer and not touched since, so
     * this only invalidates: the CPU now sees what the engine wrote. */
    if (!write) dma->flush(io->context, dma->buffer, bytes);
    return B2L_SD_OK;
}

static inline int b2l_sd_dma_read_blocks(struct b2l_sd_io *io, uint32_t lba, uint32_t blocks, void *out)
{
    int error;
    if (!out || !blocks || !io->dma || blocks > io->dma->buffer_bytes / B2L_SD_BLOCK_SIZE)
        return B2L_SD_BAD_ARGUMENT;
    error = b2l_sd_dma_run(io, 0, lba, blocks);
    if (!error) memcpy(out, io->dma->buffer, (size_t)blocks * B2L_SD_BLOCK_SIZE);
    return error;
}

/* Like b2l_sd_write_blocks: returns after programming and a clean status. */
static inline int b2l_sd_dma_write_blocks(struct b2l_sd_io *io, uint32_t lba, uint32_t blocks,
    const void *in)
{
    int error;
    if (!in || !blocks || !io->dma || blocks > io->dma->buffer_bytes / B2L_SD_BLOCK_SIZE)
        return B2L_SD_BAD_ARGUMENT;
    memcpy(io->dma->buffer, in, (size_t)blocks * B2L_SD_BLOCK_SIZE);
    error = b2l_sd_dma_run(io, 1, lba, blocks);
    if (!error) error = b2l_sd_check(io);
    return error;
}

/* Each block read again by programmed I/O and compared with expected
 * (blocks * 512 bytes). A difference is B2L_SD_DMA_ERROR. */
static inline int b2l_sd_pio_compare(struct b2l_sd_io *io, uint32_t lba, uint32_t blocks,
    const unsigned char *expected)
{
    unsigned char block[B2L_SD_BLOCK_SIZE];
    for (uint32_t i = 0; i < blocks; i++) {
        int error = b2l_sd_read_blocks(io, lba + i, 1, block);
        if (error) return error;
        if (memcmp(block, expected + (size_t)i * B2L_SD_BLOCK_SIZE, B2L_SD_BLOCK_SIZE))
            return B2L_SD_DMA_ERROR;
    }
    return B2L_SD_OK;
}

/* Before the engine is trusted: blocks at lba by DMA into a bounce buffer
 * filled with a pattern, then each block again by programmed I/O, compared.
 * A stale or partial DMA result, a wrong address or missing cache maintenance
 * all show as a difference (B2L_SD_DMA_ERROR). The card is not written. */
static inline int b2l_sd_dma_self_test(struct b2l_sd_io *io, uint32_t lba, uint32_t blocks)
{
    int error;
    if (!io->dma || !blocks || blocks > io->dma->buffer_bytes / B2L_SD_BLOCK_SIZE)
        return B2L_SD_BAD_ARGUMENT;
    memset(io->dma->buffer, 0xa5, (size_t)blocks * B2L_SD_BLOCK_SIZE);
    error = b2l_sd_dma_run(io, 0, lba, blocks);
    if (error) return error;
    return b2l_sd_pio_compare(io, lba, blocks, io->dma->buffer);
}

/* Find a way of running the engine that reads both ranges correctly (the
 * second may be empty). Every variant that fails is reported (the dump of
 * its failed transfer is in io->dma->dump, valid unless the data merely
 * differed), then the card is brought back to a clean transfer state. On
 * failure the wrapper's AXI setting is as firmware left it and *lost tells
 * whether the card can still be used by programmed I/O. */
static inline int b2l_sd_dma_probe(struct b2l_sd_io *io, uint32_t lba_a, uint32_t blocks_a,
    uint32_t lba_b, uint32_t blocks_b,
    void (*report)(struct b2l_sd_io *io, int variant, int error), int *lost)
{
    struct b2l_sd_dma *dma = io->dma;
    uint32_t axi;
    int error = B2L_SD_BAD_ARGUMENT;
    *lost = 0;
    if (!dma) return B2L_SD_BAD_ARGUMENT;
    axi = b2l_sd_rd(io, B2L_SD_AXI_CTRL);
    if (!(axi & B2L_SD_AXI_NON_BLOCKING_WRITE)) b2l_sd_wr(io, B2L_SD_AXI_CTRL, axi | B2L_SD_AXI_NON_BLOCKING_WRITE);
    for (int variant = 0; variant < B2L_SD_DMA_VARIANTS; variant++) {
        /* Nothing to turn off: the same as the first variant. */
        if (variant == B2L_SD_DMA_NO_READ_THRESHOLD && !(io->cdthrctl & B2L_SD_CDTHRCTL_READ)) continue;
        dma->variant = variant;
        dma->dump.valid = 0;
        error = b2l_sd_dma_self_test(io, lba_a, blocks_a);
        if (!error && blocks_b) error = b2l_sd_dma_self_test(io, lba_b, blocks_b);
        if (!error) return B2L_SD_OK;
        if (error == B2L_SD_BAD_ARGUMENT) break;
        if (report) report(io, variant, error);
        *lost = b2l_sd_recover(io);
        if (*lost) break;
    }
    dma->variant = B2L_SD_DMA_LINUX;
    if (!(axi & B2L_SD_AXI_NON_BLOCKING_WRITE)) b2l_sd_wr(io, B2L_SD_AXI_CTRL, axi);
    return error;
}

struct b2l_sd_result {
    unsigned attempts;      /* transfers started */
    int error;              /* first transfer error, 0 if none */
    int lost;               /* recovery error: the card must not be used again */
    uint32_t rintsts, status, response; /* at the first transfer error */
    uint32_t idsts;         /* IDMAC status at the first transfer error */
    unsigned dma, dma_errors; /* attempts made by DMA; of them, engine failures */
};

/* This transfer may go by DMA: an engine is set up, the direction is allowed
 * and the data fits the bounce buffer. */
static inline int b2l_sd_use_dma(const struct b2l_sd_io *io, int write, uint32_t blocks)
{
    return io->dma && (!write || !io->dma->reads_only) && blocks &&
        blocks <= io->dma->buffer_bytes / B2L_SD_BLOCK_SIZE;
}

/* A failed transfer is repeated only after the card is back in a clean
 * transfer state; rewriting the same blocks is harmless. After an engine
 * failure (B2L_SD_DMA_ERROR) the remaining attempts of this transfer use
 * programmed I/O. Returns the last transfer error. result->lost tells the
 * caller to stop using the card. */
static inline int b2l_sd_transfer(struct b2l_sd_io *io, int write, uint32_t lba, uint32_t blocks,
    void *in_out, unsigned attempts, struct b2l_sd_result *result)
{
    int error = B2L_SD_BAD_ARGUMENT;
    int dma = b2l_sd_use_dma(io, write, blocks);
    memset(result, 0, sizeof(*result));
    while (result->attempts < attempts) {
        result->attempts++;
        if (dma) {
            result->dma++;
            error = write ? b2l_sd_dma_write_blocks(io, lba, blocks, in_out) :
                b2l_sd_dma_read_blocks(io, lba, blocks, in_out);
        } else {
            error = write ? b2l_sd_write_blocks(io, lba, blocks, in_out) :
                b2l_sd_read_blocks(io, lba, blocks, in_out);
        }
        if (!error || error == B2L_SD_BAD_ARGUMENT) break;
        if (!result->error) {
            result->error = error;
            result->rintsts = io->last_rintsts;
            result->status = io->last_status;
            result->response = io->last_response;
            result->idsts = io->dma ? io->dma->last_idsts : 0;
        }
        if (dma && error == B2L_SD_DMA_ERROR) { result->dma_errors++; dma = 0; }
        result->lost = b2l_sd_recover(io);
        if (result->lost) break;
    }
    return error;
}
#endif
