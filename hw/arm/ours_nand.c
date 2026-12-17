/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ours-nand-ctrl: SPI-NAND controller plus one SPI-NAND die (GigaDevice
 * style), as seen by the application core of the machine.
 *
 * This file is original work.  The register behaviour was decoded from the
 * guest firmware's use of the block; nothing here is derived from third-party
 * emulator sources.  Claim tags used in comments:
 *   [static]   decoded from the guest firmware's code
 *   [inferred] reasoning from use, or from public NAND datasheet conventions
 *
 * Model summary
 *   - Registers (0x1000 bytes): command +0x00, control +0x04, TX FIFO +0x08,
 *     status +0x0c, RX FIFO +0x10, clear +0x18; every other word is a plain
 *     read/write word (the AP's config setters read-modify-write them).
 *   - Commands execute synchronously, so busy never shows and no timers are
 *     used.  All TX bytes are kept in a deep buffer, so "free TX" is a
 *     constant 16 and the AP's FIFO fill loop never spins.
 *   - The aperture window serves bytes of the die's page cache register.
 *   - Page storage is sparse and lives in memory only.
 */
#include "qemu/osdep.h"
#include "s4_snapshot.h"
#include "qapi/error.h"
#include "qemu/bitops.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/sysbus.h"
#include "ours_nand.h"

OBJECT_DECLARE_SIMPLE_TYPE(OursNandState, OURS_NAND_CTRL)

/* ---- register map [static] --------------------------------------------- */
#define REG_CMD      0x00
#define REG_CTRL     0x04
#define REG_TXFIFO   0x08
#define REG_STATUS   0x0c
#define REG_RXFIFO   0x10
#define REG_CLEAR    0x18
#define REG_DMACFG   0x1c   /* config word: bit1 TX DMA enable, bit2 RX DMA enable, [17:16] RX pop unit */

#define CTRL_XFER        (1u << 0)   /* set by form B/C, cleared by form A */
#define CMD_FORM_C       (1u << 8)   /* form C marker; RX count in [25:13] */
#define DMACFG_TX_DMA    (1u << 1)   /* [static] */
#define DMACFG_RX_DMA    (1u << 2)   /* [static] */
/* [static] the pop-unit helper takes arg 1/2/4 and writes field 0/1/2 */
#define DMACFG_WIDTH_SHIFT 16
#define DMACFG_WIDTH_LEN   2

#define REG_BYTES    0x1000
#define REG_WORDS    (REG_BYTES / 4)
#define CACHE_WINDOW 0x10000

/* ---- die geometry [static: AP descriptor] ------------------------------ */
#define PAGE_DATA        2048
#define PAGE_SPARE       128
#define PAGE_FULL        (PAGE_DATA + PAGE_SPARE)    /* 2176 */
#define PAGES_PER_BLOCK  64
#define NUM_BLOCKS       1024
#define NUM_ROWS         (PAGES_PER_BLOCK * NUM_BLOCKS)

#define TX_CAP           16384      /* >= 4352 */
#define RX_CAP           16384      /* >= 8191, the largest count field */
#define FREE_TX_ENTRIES  16

/* Feature addresses and power-up values [inferred: public datasheet] */
#define FEAT_PROT        0xa0
#define FEAT_CONFIG      0xb0
#define FEAT_STATUS      0xc0
#define FEAT_DRIVE       0xd0
#define FEAT_STATUS2     0xf0
#define PROT_DEFAULT     0x38       /* BP2..BP0 set: all blocks protected */
#define CONFIG_DEFAULT   0x10       /* ECC_EN set */
#define STATUS2_DEFAULT  0x08       /* BPS set; ECC status bits 0 */
#define ST_WEL           0x02
#define ST_EFAIL         0x04
#define ST_PFAIL         0x08
#define PROT_ALL_MASK    0x3e       /* BP2..BP0, INV, CMP */
#define PROT_ALL_VALUE   0x38       /* BP=111, INV=CMP=0: every block protected */

struct OursNandState {
    SysBusDevice parent_obj;

    MemoryRegion ctrl_mr;
    MemoryRegion cache_mr;

    int trace;                       /* OURS_NAND_TRACE: 0 off, 1 cmds+regs, 2 +aperture, 3 +plain config registers */

    /* controller */
    uint32_t regs[REG_WORDS];        /* backing words; index 1 is control */
    uint8_t  seen[REG_WORDS];        /* unknown-offset log-once flags */
    uint32_t cmd_word;
    bool     pending;                /* B/C command waiting for TX bytes */
    uint32_t pend_cmd;
    uint32_t pend_txn;
    uint8_t  txbuf[TX_CAP];
    uint32_t tx_len;
    uint8_t  rxbuf[RX_CAP];
    uint32_t rx_pos;
    uint32_t rx_len;
    bool     load_active;            /* program-load data streaming into cache */
    uint32_t load_pos;
    bool     warned_rx_empty;
    bool     warned_load_overrun;
    bool     warned_aperture_write;
    bool     have_status;            /* trace de-duplication of status polls */
    uint32_t last_status;
    uint32_t status_repeats;

    /* die */
    uint8_t    cache[PAGE_FULL];     /* page cache register */
    GHashTable *pages;               /* row -> PAGE_FULL byte buffer */
    bool       wel;
    bool       st_efail;             /* feature C0 bit2 latch */
    bool       st_pfail;             /* feature C0 bit3 latch */
    bool       por_armed;            /* 0x66 seen, next opcode 0x99 is a power-on reset */
    uint8_t    f_prot;
    uint8_t    f_config;
    uint8_t    f_drive;
};

#define TR(s, fmt, ...) \
    do { \
        if ((s)->trace >= 1) { \
            fprintf(stderr, "ours-nand: " fmt, ##__VA_ARGS__); \
        } \
    } while (0)

/* ---- small helpers ----------------------------------------------------- */

static uint32_t ctrl_txcount(OursNandState *s)
{
    return extract32(s->regs[REG_CTRL >> 2], 12, 13);
}

static uint32_t rx_count(OursNandState *s)
{
    return s->rx_len - s->rx_pos;
}

/* Start a fresh RX batch: unread bytes are kept, consumed ones dropped. */
static void rx_begin(OursNandState *s)
{
    if (s->rx_pos == s->rx_len) {
        s->rx_pos = 0;
        s->rx_len = 0;
    }
}

static void rx_push(OursNandState *s, uint8_t b)
{
    if (s->rx_len >= RX_CAP) {
        qemu_log_mask(LOG_GUEST_ERROR, "ours-nand: RX buffer full, byte dropped\n");
        return;
    }
    s->rxbuf[s->rx_len++] = b;
}

static uint8_t rx_pop(OursNandState *s)
{
    if (s->rx_pos < s->rx_len) {
        return s->rxbuf[s->rx_pos++];
    }
    if (!s->warned_rx_empty) {
        s->warned_rx_empty = true;
        qemu_log_mask(LOG_GUEST_ERROR, "ours-nand: RX FIFO read while empty\n");
    }
    return 0xff;
}

static uint32_t status_value(OursNandState *s)
{
    uint32_t n = rx_count(s);
    uint32_t v = 0;                          /* bit0 busy: never */

    if (n == 0) {
        v |= 1u << 3;                        /* RX empty */
    }
    v |= (n > 31 ? 31 : n) << 4;             /* RX occupancy */
    v |= FREE_TX_ENTRIES << 9;               /* free TX entries */
    return v;
}

/* ---- the die ----------------------------------------------------------- */

static void die_reset(OursNandState *s)
{
    s->wel = false;                          /* feature registers survive */
    s->st_efail = false;                     /* [inferred] datasheet: reset clears fail bits */
    s->st_pfail = false;
}

/* 66h then 99h: power-on reset, feature registers return to power-up values. */
static void die_power_on_reset(OursNandState *s)
{
    die_reset(s);
    s->f_prot = PROT_DEFAULT;
    s->f_config = CONFIG_DEFAULT;
    s->f_drive = 0;                          /* D0 default is not documented */
}

static uint8_t feature_read(OursNandState *s, uint8_t addr)
{
    switch (addr) {
    case FEAT_PROT:    return s->f_prot;
    case FEAT_CONFIG:  return s->f_config;
    case FEAT_STATUS:                        /* OIP, ECC: 0 */
        return (s->wel ? ST_WEL : 0) | (s->st_efail ? ST_EFAIL : 0) |
               (s->st_pfail ? ST_PFAIL : 0);
    case FEAT_DRIVE:   return s->f_drive;
    case FEAT_STATUS2: return STATUS2_DEFAULT;
    default:
        qemu_log_mask(LOG_UNIMP, "ours-nand: get-feature 0x%02x unmodelled, reads 0\n",
                      addr);
        return 0;
    }
}

static void feature_write(OursNandState *s, uint8_t addr, uint8_t val)
{
    switch (addr) {
    case FEAT_PROT:   s->f_prot = val; break;
    case FEAT_CONFIG: s->f_config = val; break;
    case FEAT_DRIVE:  s->f_drive = val; break;
    case FEAT_STATUS:
    case FEAT_STATUS2:
        TR(s, "set-feature 0x%02x is read-only, ignored\n", addr);
        break;
    default:
        qemu_log_mask(LOG_UNIMP,
                      "ours-nand: set-feature 0x%02x=0x%02x unmodelled, ignored\n",
                      addr, val);
        break;
    }
}

/* OURS_NAND_WLOG (default off): one line per stored program and erase (virtual ms, what, row). */
static void wlog(const char *what, uint32_t row)
{
    static FILE *f; static int st;
    if (!st) { const char *p = getenv("OURS_NAND_WLOG"); st = 1; if (p && *p) { f = fopen(p, "w"); } }
    if (f) { fprintf(f, "%" PRId64 "\t%s\t%u\n", qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL), what, row); fflush(f); }
}

static uint32_t row_of(uint32_t row)
{
    if (row >= NUM_ROWS) {
        qemu_log_mask(LOG_GUEST_ERROR, "ours-nand: row 0x%x out of range, masked\n", row);
    }
    return row & (NUM_ROWS - 1);
}

static void die_page_read(OursNandState *s, uint32_t row)
{
    const uint8_t *p;

    row = row_of(row);
    p = g_hash_table_lookup(s->pages, GUINT_TO_POINTER(row));
    if (p) {
        memcpy(s->cache, p, PAGE_FULL);
    } else {
        memset(s->cache, 0xff, PAGE_FULL);
    }
    TR(s, "  page-read row=0x%x (block %u page %u) %s\n", row,
       row / PAGES_PER_BLOCK, row % PAGES_PER_BLOCK, p ? "stored" : "blank");
}

/*
 * Only the power-up case is modelled: BP=111 with INV and CMP clear protects
 * every block.  Partial ranges are not modelled [inferred: datasheet].
 */
static bool die_all_protected(OursNandState *s)
{
    return (s->f_prot & PROT_ALL_MASK) == PROT_ALL_VALUE;
}

static void die_program_exec(OursNandState *s, uint32_t row)
{
    uint8_t *p;
    int i;

    if (!s->wel) {
        TR(s, "  program-exec row=0x%x ignored, WEL clear\n", row);
        return;
    }
    s->st_pfail = false;                     /* [inferred] cleared at program execute */
    if (die_all_protected(s)) {
        s->st_pfail = true;
        s->wel = false;
        TR(s, "  program-exec row=0x%x blocked, all blocks protected, P_FAIL\n", row);
        return;
    }
    row = row_of(row);
    p = g_hash_table_lookup(s->pages, GUINT_TO_POINTER(row));
    if (!p) {
        p = g_malloc(PAGE_FULL);
        memset(p, 0xff, PAGE_FULL);
        g_hash_table_insert(s->pages, GUINT_TO_POINTER(row), p);
    }
    for (i = 0; i < PAGE_FULL; i++) {
        p[i] &= s->cache[i];                 /* NAND programming can only clear bits */
    }
    s->wel = false;
    wlog("program", row);
    TR(s, "  program-exec row=0x%x stored\n", row);
}

static void die_block_erase(OursNandState *s, uint32_t row)
{
    uint32_t block, i;

    if (!s->wel) {
        TR(s, "  block-erase row=0x%x ignored, WEL clear\n", row);
        return;
    }
    s->st_efail = false;                     /* [inferred] cleared at erase start */
    if (die_all_protected(s)) {
        s->st_efail = true;
        s->wel = false;
        TR(s, "  block-erase row=0x%x blocked, all blocks protected, E_FAIL\n", row);
        return;
    }
    block = row_of(row) / PAGES_PER_BLOCK;
    for (i = 0; i < PAGES_PER_BLOCK; i++) {
        g_hash_table_remove(s->pages,
                            GUINT_TO_POINTER(block * PAGES_PER_BLOCK + i));
    }
    s->wel = false;
    wlog("erase", block * PAGES_PER_BLOCK);
    TR(s, "  block-erase block=%u\n", block);
}

/* Append one byte to the cache register while a program-load is streaming. */
static void load_put(OursNandState *s, uint8_t b)
{
    if (s->load_pos < PAGE_FULL) {
        s->cache[s->load_pos++] = b;
    } else if (!s->warned_load_overrun) {
        s->warned_load_overrun = true;
        qemu_log_mask(LOG_GUEST_ERROR,
                      "ours-nand: program-load data beyond %d bytes dropped\n",
                      PAGE_FULL);
    }
}

/* ---- host DMA hooks ------------------------------------------------------ */

static OursNandState *the_nand;              /* one controller per machine */
static OursNandKickFn rx_kick_fn;
static void *rx_kick_opaque;

static void kick_rx(OursNandState *s)
{
    if (rx_kick_fn && s == the_nand) {
        rx_kick_fn(rx_kick_opaque);
    }
}

void ours_nand_export(const char *path);
void ours_nand_export(const char *path)      /* the die's data bytes, row 0 first, as the model holds them now */
{
    FILE *f = fopen(path, "wb"); uint8_t blank[PAGE_DATA]; memset(blank, 0xff, sizeof(blank));
    if (!f || !the_nand) { fprintf(stderr, "ours-nand: export to %s failed\n", path); return; }
    for (uint32_t r = 0; r < NUM_ROWS; r++) {
        const uint8_t *p = g_hash_table_lookup(the_nand->pages, GUINT_TO_POINTER(r)); fwrite(p ? p : blank, 1, PAGE_DATA, f);
    }
    fclose(f);
}

uint32_t ours_nand_rx_pending(void)
{
    return the_nand ? rx_count(the_nand) : 0;
}

void ours_nand_set_rx_kick(OursNandKickFn fn, void *opaque)
{
    rx_kick_fn = fn;
    rx_kick_opaque = opaque;
}

/* ---- command execution ------------------------------------------------- */

/* Opcode sets below follow GD5F1GM7 Rev1.3 Table 6-1, in table order. */
static bool op_is_cache_read(uint32_t op)
{
    switch (op) {
    case 0x03: case 0x0b: case 0x3b: case 0x6b: case 0xbb: case 0xeb:
        return true;
    default:
        return false;
    }
}

static bool op_is_prog_load(uint32_t op)
{
    return op == 0x02 || op == 0x32 || op == 0x84 || op == 0xc4 || op == 0x34;
}

/*
 * Run one command.  xfer=false is form A (opcode | arg << 8, no TX phase
 * bound to the command); xfer=true is form B/C with txn bytes of TX data in
 * txbuf and, for form C, an RX count in the command word.
 */
static void ours_nand_exec(OursNandState *s, uint32_t cmd, bool xfer, uint32_t txn)
{
    uint32_t op = cmd & 0xff;
    uint32_t arg = cmd >> 8;                 /* form A only */
    uint32_t rxn = 0;
    const uint8_t *tx = s->txbuf;
    uint32_t row = 0, col = 0, i;
    bool have_row = false;
    bool por_armed;

    if (xfer) {
        if (cmd & CMD_FORM_C) {
            rxn = extract32(cmd, 13, 13);
        }
        if (txn >= 3) {
            row = (tx[0] << 16) | (tx[1] << 8) | tx[2];
            have_row = true;
        }
        if (txn >= 2) {
            col = ((tx[0] << 8) | tx[1]) & 0xfff;
        }
    } else {
        txn = s->tx_len;
        row = arg & 0xffffff;
        have_row = true;
        col = arg & 0xfff;
    }

    TR(s, "cmd op=0x%02x form=%c arg=0x%06x txn=%u rxn=%u\n", op,
       xfer ? ((cmd & CMD_FORM_C) ? 'C' : 'B') : 'A', xfer ? 0 : arg, txn, rxn);

    /* 66h arms the next opcode only; any other opcode disarms it. */
    por_armed = s->por_armed;
    s->por_armed = (op == 0x66);

    switch (op) {
    case 0xff:                               /* reset [static: open path, form B, 0 TX] */
        die_reset(s);
        TR(s, "  reset\n");
        break;
    case 0x66:                               /* [inferred] enable power-on reset */
        break;
    case 0x99:
        if (por_armed) {
            die_power_on_reset(s);
            TR(s, "  power-on reset\n");
        } else {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "ours-nand: 0x99 without a preceding 0x66, ignored\n");
        }
        break;
    case 0xb9:                               /* deep power down / release [static: the */
    case 0xab:                               /* suspend/resume path]; no model needed */
        break;
    case 0x06:
        s->wel = true;
        TR(s, "  write-enable\n");
        break;
    case 0x04:
        s->wel = false;
        TR(s, "  write-disable\n");
        break;
    case 0x9f:                               /* [static: TX one dummy, RX 3] */
        rx_begin(s);
        for (i = 0; i < rxn; i++) {
            rx_push(s, (i & 1) ? 0x81 : 0xc8);   /* c8 81 c8 [81 c8 ...] */
        }
        TR(s, "  read-id -> %u bytes\n", rxn);
        break;
    case 0x0f: {                             /* get feature: TX = address */
        uint8_t addr = txn ? tx[0] : 0xff;
        uint8_t val = txn ? feature_read(s, addr) : 0xff;

        if (!txn) {
            qemu_log_mask(LOG_GUEST_ERROR, "ours-nand: get-feature without address\n");
        }
        rx_begin(s);
        for (i = 0; i < rxn; i++) {
            rx_push(s, val);
        }
        TR(s, "  get-feature 0x%02x = 0x%02x\n", addr, val);
        break;
    }
    case 0x1f:                               /* set feature: TX = address, value */
        if (txn >= 2) {
            feature_write(s, tx[0], tx[1]);
            TR(s, "  set-feature 0x%02x = 0x%02x\n", tx[0], tx[1]);
        } else {
            qemu_log_mask(LOG_GUEST_ERROR, "ours-nand: set-feature with %u TX bytes\n", txn);
        }
        break;
    case 0xc2:                               /* die select [static: TX one byte] */
        TR(s, "  die-select 0x%02x (single die, ignored)\n", txn ? tx[0] : 0);
        break;
    case 0x13:                               /* page read [static: form A, row in arg] */
        if (have_row) {
            die_page_read(s, row);
        } else {
            qemu_log_mask(LOG_GUEST_ERROR, "ours-nand: page-read without row\n");
        }
        break;
    case 0x10:                               /* program execute [static: form A, row] */
        if (have_row) {
            die_program_exec(s, row);
        } else {
            qemu_log_mask(LOG_GUEST_ERROR, "ours-nand: program-exec without row\n");
        }
        break;
    case 0xd8:                               /* block erase [static: form A, row] */
        if (have_row) {
            die_block_erase(s, row);
        } else {
            qemu_log_mask(LOG_GUEST_ERROR, "ours-nand: block-erase without row\n");
        }
        break;
    default:
        if (op_is_prog_load(op)) {
            const uint8_t *data;
            uint32_t len;

            if (op == 0x02 || op == 0x32) {
                memset(s->cache, 0xff, PAGE_FULL);   /* [inferred] datasheet: plain load starts from a blank cache */
            }
            s->load_pos = col;
            if (xfer) {
                data = (txn > 2) ? tx + 2 : tx;
                len = (txn > 2) ? txn - 2 : 0;
            } else {
                data = tx;
                len = txn;
            }
            for (i = 0; i < len; i++) {
                load_put(s, data[i]);
            }
            s->load_active = !xfer;          /* form A: more data may stream in */
            TR(s, "  program-load col=%u first=%u bytes\n", col, len);
        } else if (op_is_cache_read(op)) {
            uint32_t n = xfer ? rxn : ctrl_txcount(s);

            rx_begin(s);
            for (i = 0; i < n; i++) {
                rx_push(s, (col + i < PAGE_FULL) ? s->cache[col + i] : 0xff);
            }
            TR(s, "  cache-read col=%u n=%u\n", col, n);
            if (n && (s->regs[REG_DMACFG >> 2] & DMACFG_RX_DMA)) {
                kick_rx(s);                  /* let the host DMA re-evaluate */
            }
        } else {
            qemu_log_mask(LOG_UNIMP, "ours-nand: unknown opcode 0x%02x\n", op);
            rx_begin(s);
            for (i = 0; i < rxn; i++) {
                rx_push(s, 0xff);
            }
        }
        break;
    }

    /* The command owned the TX bytes (any surplus is dropped). */
    if (xfer && s->tx_len > txn) {
        TR(s, "  %u extra TX bytes dropped\n", s->tx_len - txn);
    }
    s->tx_len = 0;
}

/* Execute a latched B/C command once enough TX bytes are in. */
static void check_pending(OursNandState *s)
{
    if (s->pending && s->tx_len >= s->pend_txn) {
        s->pending = false;
        ours_nand_exec(s, s->pend_cmd, true, s->pend_txn);
    }
}

static void tx_push(OursNandState *s, uint8_t b)
{
    if (s->load_active) {
        load_put(s, b);
        return;
    }
    if (s->tx_len >= TX_CAP) {
        qemu_log_mask(LOG_GUEST_ERROR, "ours-nand: TX buffer full, byte dropped\n");
        return;
    }
    s->txbuf[s->tx_len++] = b;
    check_pending(s);
}

static void cmd_write(OursNandState *s, uint32_t cmd)
{
    bool xfer = s->regs[REG_CTRL >> 2] & CTRL_XFER;

    s->cmd_word = cmd;
    if (s->pending) {
        TR(s, "pending command 0x%08x superseded\n", s->pend_cmd);
        s->pending = false;
    }
    s->load_active = false;
    if (!xfer) {
        ours_nand_exec(s, cmd, false, 0);
    } else {
        s->pend_cmd = cmd;
        s->pend_txn = ctrl_txcount(s);
        s->pending = true;
        check_pending(s);
    }
}

static void clear_write(OursNandState *s, uint32_t v)
{
    /* bit0 = RX side, bit1 = TX side [inferred from where the AP uses 1 and 2] */
    if (v & 1) {
        s->rx_pos = s->rx_len = 0;
    }
    if (v & 2) {
        s->tx_len = 0;
        s->load_active = false;
    }
    s->pending = false;
}

/* ---- register window --------------------------------------------------- */

static bool known_config(hwaddr off)
{
    switch (off) {
    case 0x14: case 0x1c: case 0x20: case 0x2c: case 0x30: case 0x34:
    case 0x38: case 0x3c: case 0x40: case 0x44: case 0x108: case 0x164:
    case 0x200: case 0x204:                  /* [inferred] RAM setters exist, use unknown */
    case 0x380:                              /* [static] read-modify-write setter */
        return true;
    default:
        return false;
    }
}

static uint32_t merge32(uint32_t old, uint64_t val, hwaddr addr, unsigned size)
{
    unsigned sh = (addr & 3) * 8;
    uint32_t mask;

    if (size >= 4) {
        return (uint32_t)val;
    }
    mask = ((1u << (size * 8)) - 1) << sh;
    return (old & ~mask) | (((uint32_t)val << sh) & mask);
}

static uint64_t ours_nand_ctrl_read(void *opaque, hwaddr addr, unsigned size)
{
    OursNandState *s = opaque;
    hwaddr off = addr & ~(hwaddr)3;
    unsigned sh = (addr & 3) * 8;
    uint32_t v;

    switch (off) {
    case REG_CMD:
        v = s->cmd_word;
        TR(s, "rd +0x00 -> 0x%08x\n", v);
        break;
    case REG_CTRL:
        v = s->regs[REG_CTRL >> 2];
        TR(s, "rd +0x04 -> 0x%08x\n", v);
        break;
    case REG_TXFIFO:
        v = 0;                               /* write-only */
        TR(s, "rd +0x08 (write-only) -> 0\n");
        break;
    case REG_STATUS:
        v = status_value(s);
        if (s->trace >= 1) {
            if (s->have_status && v == s->last_status) {
                if (++s->status_repeats == 64) {
                    TR(s, "rd +0x0c -> 0x%08x (x64 repeats)\n", v);
                    s->status_repeats = 0;
                }
            } else {
                TR(s, "rd +0x0c -> 0x%08x\n", v);
                s->status_repeats = 0;
            }
            s->have_status = true;
            s->last_status = v;
        }
        break;
    case REG_RXFIFO:
        /*
         * [static] the pop unit is +0x1c[17:16] (0 = 1 byte, 1 = 2, 2 = 4),
         * set by the guest's pop-unit helper; the access size does not matter.
         * The bytes come back packed little-endian.  The guest's PIO helper is a
         * plain load that uses the low byte, with the field at its reset value 0.
         */
        {
            unsigned unit = extract32(s->regs[REG_DMACFG >> 2],
                                      DMACFG_WIDTH_SHIFT, DMACFG_WIDTH_LEN);
            unsigned nbytes, i;

            if (unit == 3 && !s->seen[REG_DMACFG >> 2]) {
                s->seen[REG_DMACFG >> 2] = 1;
                qemu_log_mask(LOG_UNIMP, "ours-nand: RX pop unit field value 3, popping 1 byte\n");
            }
            nbytes = (unit == 1) ? 2 : (unit == 2) ? 4 : 1;
            v = 0;
            for (i = 0; i < nbytes; i++) {
                v |= (uint32_t)rx_pop(s) << (8 * i);
            }
        }
        TR(s, "rd +0x10 -> 0x%08x (size %u, %u left)\n", v, size, rx_count(s));
        return (v >> sh) & (size >= 4 ? 0xffffffffu : ((1u << (size * 8)) - 1));
    case REG_CLEAR:
        v = 0;
        TR(s, "rd +0x18 -> 0\n");
        break;
    default:
        v = s->regs[off >> 2];
        if (s->trace >= 3) {
            fprintf(stderr, "ours-nand: rd +0x%03x -> 0x%08x (config)\n", (unsigned)off, v);
        }
        if (!known_config(off) && !s->seen[off >> 2]) {
            s->seen[off >> 2] = 1;
            qemu_log_mask(LOG_UNIMP, "ours-nand: read of unknown register +0x%03x\n",
                          (unsigned)off);
        }
        break;
    }
    return (v >> sh) & (size >= 4 ? 0xffffffffu : ((1u << (size * 8)) - 1));
}

static void ours_nand_ctrl_write(void *opaque, hwaddr addr, uint64_t val,
                                 unsigned size)
{
    OursNandState *s = opaque;
    hwaddr off = addr & ~(hwaddr)3;
    uint32_t v;

    switch (off) {
    case REG_CMD:
        v = merge32(s->cmd_word, val, addr, size);
        TR(s, "wr +0x00 <- 0x%08x\n", v);
        cmd_write(s, v);
        break;
    case REG_CTRL: {
        uint32_t old = s->regs[REG_CTRL >> 2];

        v = merge32(old, val, addr, size);
        s->regs[REG_CTRL >> 2] = v;
        TR(s, "wr +0x04 <- 0x%08x (txcount %u, xfer %u)\n", v,
           extract32(v, 12, 13), v & 1);
        if ((old & CTRL_XFER) && !(v & CTRL_XFER) && s->pending) {
            TR(s, "leave transaction cancels pending command\n");
            s->pending = false;
        }
        break;
    }
    case REG_TXFIFO: {
        unsigned i;
        unsigned n = size > 4 ? 4 : size;

        TR(s, "wr +0x08 <- 0x%x (size %u)\n", (unsigned)val, size);
        for (i = 0; i < n; i++) {
            tx_push(s, (val >> (8 * i)) & 0xff);
        }
        break;
    }
    case REG_STATUS:
    case REG_RXFIFO:
        /* [static] the guest's suspend/resume restore loop writes these by design */
        TR(s, "wr +0x%02x ignored (read-only)\n", (unsigned)off);
        break;
    case REG_CLEAR:
        v = merge32(0, val, addr, size);
        TR(s, "wr +0x18 <- 0x%x\n", v);
        clear_write(s, v);
        break;
    default:
        s->regs[off >> 2] = merge32(s->regs[off >> 2], val, addr, size);
        if (s->trace >= 3) {
            fprintf(stderr, "ours-nand: wr +0x%03x <- 0x%08x (config)\n", (unsigned)off, s->regs[off >> 2]);
        }
        if (!known_config(off) && !s->seen[off >> 2]) {
            s->seen[off >> 2] = 1;
            qemu_log_mask(LOG_UNIMP, "ours-nand: write of unknown register +0x%03x\n",
                          (unsigned)off);
        }
        break;
    }
}

static const MemoryRegionOps ours_nand_ctrl_ops = {
    .read = ours_nand_ctrl_read,
    .write = ours_nand_ctrl_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* ---- cache aperture ----------------------------------------------------- */

static uint64_t ours_nand_cache_read(void *opaque, hwaddr addr, unsigned size)
{
    OursNandState *s = opaque;
    uint64_t v = 0;
    unsigned i;

    for (i = 0; i < size; i++) {
        hwaddr a = addr + i;
        uint8_t b = (a < PAGE_FULL) ? s->cache[a] : 0xff;

        v |= (uint64_t)b << (8 * i);
    }
    if (s->trace >= 2) {
        fprintf(stderr, "ours-nand: aperture rd +0x%04x size %u -> 0x%x\n",
                (unsigned)addr, size, (unsigned)v);
    }
    return v;
}

static void ours_nand_cache_write(void *opaque, hwaddr addr, uint64_t val,
                                  unsigned size)
{
    OursNandState *s = opaque;
    unsigned i;

    /* [static] the guest only reads here; accepted for robustness */
    if (!s->warned_aperture_write) {
        s->warned_aperture_write = true;
        qemu_log_mask(LOG_UNIMP,
                      "ours-nand: aperture write (the guest never does this)\n");
    }
    for (i = 0; i < size; i++) {
        hwaddr a = addr + i;

        if (a < PAGE_FULL) {
            s->cache[a] = (val >> (8 * i)) & 0xff;
        }
    }
    if (s->trace >= 2) {
        fprintf(stderr, "ours-nand: aperture wr +0x%04x size %u <- 0x%x\n",
                (unsigned)addr, size, (unsigned)val);
    }
}

static const MemoryRegionOps ours_nand_cache_ops = {
    .read = ours_nand_cache_read,
    .write = ours_nand_cache_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/* ---- QOM ---------------------------------------------------------------- */

/* S4 (EMU-ONLY): the page table is heap data.  Only pages that differ from the seeded image (and seeded pages that were erased) are saved. */
static uint64_t *nand_seed_hash;             /* per row: FNV-1a of the seeded page, 0 = absent */

static uint64_t nand_page_hash(const uint8_t *p)
{
    uint64_t h = 1469598103934665603ull;
    for (int i = 0; i < PAGE_FULL; i++) {
        h = (h ^ p[i]) * 1099511628211ull;
    }
    return h ? h : 1;
}

static void ours_nand_s4_xfer(S4IO *io, void *opaque)
{
    OursNandState *s = opaque;
    uint32_t n = 0, row;
    GByteArray *tmp = NULL;

    if (!s4_loading(io)) {
        tmp = g_byte_array_new();
        for (row = 0; row < NUM_ROWS; row++) {
            uint8_t *p = g_hash_table_lookup(s->pages, GUINT_TO_POINTER(row));
            uint64_t want = nand_seed_hash ? nand_seed_hash[row] : 0;
            uint64_t now = p ? nand_page_hash(p) : 0;
            if (now != want) {
                uint8_t present = p != NULL;
                g_byte_array_append(tmp, (uint8_t *)&row, 4);
                g_byte_array_append(tmp, &present, 1);
                if (p) {
                    g_byte_array_append(tmp, p, PAGE_FULL);
                }
                n++;
            }
        }
        s4_xfer(io, &n, 4);
        s4_xfer(io, tmp->data, tmp->len);
        g_byte_array_free(tmp, true);
    } else {
        s4_xfer(io, &n, 4);
        for (uint32_t i = 0; i < n; i++) {
            uint8_t present;
            s4_xfer(io, &row, 4);
            s4_xfer(io, &present, 1);
            if (row >= NUM_ROWS) {
                return;
            }
            if (present) {
                uint8_t *p = g_malloc(PAGE_FULL);
                s4_xfer(io, p, PAGE_FULL);
                g_hash_table_insert(s->pages, GUINT_TO_POINTER(row), p);
            } else {
                g_hash_table_remove(s->pages, GUINT_TO_POINTER(row));
            }
        }
    }
}

void ours_nand_s4_register(void)
{
    if (the_nand) {
        s4_register("ours-nand-pages", ours_nand_s4_xfer, the_nand);
    }
}

static void ours_nand_reset(DeviceState *dev)
{
    OursNandState *s = OURS_NAND_CTRL(dev);

    memset(s->regs, 0, sizeof(s->regs));
    s->cmd_word = 0;
    s->pending = false;
    s->tx_len = 0;
    s->rx_pos = s->rx_len = 0;
    s->load_active = false;
    s->load_pos = 0;
    s->have_status = false;
    s->status_repeats = 0;
    memset(s->cache, 0xff, sizeof(s->cache));
    s->wel = false;
    s->st_efail = false;
    s->st_pfail = false;
    s->por_armed = false;
    s->f_prot = PROT_DEFAULT;
    s->f_config = CONFIG_DEFAULT;
    s->f_drive = 0;
    /* stored pages are non-volatile: they survive a device reset */
}

static void ours_nand_init(Object *obj)
{
    OursNandState *s = OURS_NAND_CTRL(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    s->pages = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
    memory_region_init_io(&s->ctrl_mr, obj, &ours_nand_ctrl_ops, s,
                          "ours-nand.regs", REG_BYTES);
    memory_region_init_io(&s->cache_mr, obj, &ours_nand_cache_ops, s,
                          "ours-nand.cache", CACHE_WINDOW);
    sysbus_init_mmio(sbd, &s->ctrl_mr);
    sysbus_init_mmio(sbd, &s->cache_mr);
}

static void ours_nand_finalize(Object *obj)
{
    OursNandState *s = OURS_NAND_CTRL(obj);

    if (the_nand == s) {
        the_nand = NULL;
    }
    if (s->pages) {
        g_hash_table_destroy(s->pages);
        s->pages = NULL;
    }
}

static void ours_nand_realize(DeviceState *dev, Error **errp)
{
    OursNandState *s = OURS_NAND_CTRL(dev);
    const char *t = getenv("OURS_NAND_TRACE");

    const char *img = getenv("OURS_NAND_IMAGE");

    s->trace = t ? atoi(t) : 0;
    the_nand = s;
    wlog("start", 0);   /* so a log without writes exists, and a missing log means no log */
    if (s->trace) {
        fprintf(stderr, "ours-nand: trace level %d\n", s->trace);
    }
    if (img && *img) {
        /*
         * Optional seed: a flat file of PAGE_DATA bytes per page, row 0
         * first (at most 65536 pages).  It is read once, here; pages that
         * are not entirely 0xff become entries of the in-memory page table
         * (spare bytes 0xff).  The file is never written: everything the
         * guest programs or erases afterwards stays in memory only.
         */
        gchar *buf = NULL;
        gsize len = 0;
        GError *err = NULL;
        guint seeded = 0;
        gsize row, i;

        if (!g_file_get_contents(img, &buf, &len, &err)) {
            error_setg(errp, "ours-nand: cannot read OURS_NAND_IMAGE %s: %s",
                       img, err->message);
            g_error_free(err);
            return;
        }
        s4_note_image("OURS_NAND_IMAGE", buf, len);   /* S5: digest of the bytes as loaded */
        for (row = 0; row < len / PAGE_DATA && row < NUM_ROWS; row++) {
            const uint8_t *src = (const uint8_t *)buf + row * PAGE_DATA;
            bool blank = true;

            for (i = 0; i < PAGE_DATA; i++) {
                if (src[i] != 0xff) {
                    blank = false;
                    break;
                }
            }
            if (!blank) {
                uint8_t *p = g_malloc(PAGE_FULL);

                memcpy(p, src, PAGE_DATA);
                memset(p + PAGE_DATA, 0xff, PAGE_FULL - PAGE_DATA);
                g_hash_table_insert(s->pages, GUINT_TO_POINTER((guint)row), p);
                seeded++;
            }
        }
        g_free(buf);
        if (s4_enabled()) {
            GHashTableIter it;
            gpointer k, v;
            nand_seed_hash = g_new0(uint64_t, NUM_ROWS);
            g_hash_table_iter_init(&it, s->pages);
            while (g_hash_table_iter_next(&it, &k, &v)) {
                nand_seed_hash[GPOINTER_TO_UINT(k)] = nand_page_hash(v);
            }
        }
        fprintf(stderr, "ours-nand: seeded %u pages from %s (read-only)\n",
                seeded, img);
    }
}

static void ours_nand_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = ours_nand_realize;
    dc->reset = ours_nand_reset;
    dc->desc = "ours SPI-NAND controller with attached die";
    dc->user_creatable = false;
}

static const TypeInfo ours_nand_types[] = {
    {
        .name = TYPE_OURS_NAND_CTRL,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(OursNandState),
        .instance_init = ours_nand_init,
        .instance_finalize = ours_nand_finalize,
        .class_init = ours_nand_class_init,
    },
};

DEFINE_TYPES(ours_nand_types)

void ours_nand_create(MemoryRegion *space, hwaddr ctrl_base, hwaddr cache_base)
{
    DeviceState *dev = qdev_new(TYPE_OURS_NAND_CTRL);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    sysbus_realize_and_unref(sbd, &error_fatal);
    memory_region_add_subregion_overlap(space, ctrl_base,
                                        sysbus_mmio_get_region(sbd, 0), 3);
    memory_region_add_subregion_overlap(space, cache_base,
                                        sysbus_mmio_get_region(sbd, 1), 3);
}

/* S5 build-time layout guard (generated by scripts/s4-tables/gen_all.sh together with hw/arm/s4_tables.inc) */
#include "s4_asserts_ours_nand.inc"
