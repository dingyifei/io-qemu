#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/notify.h"
#include "sysemu/cpu-timers.h"
#include "sysemu/sysemu.h"
#include "best1700_uart.h"
#include "ours_uart0_core.h"

#define BEST1700_UART_DATA   0x00
#define BEST1700_UART_RSR    0x04
#define BEST1700_UART_STATUS 0x18
#define BEST1700_UART_CR     0x30
#define BEST1700_UART_LCR    0x2c
#define BEST1700_UART_IFLS   0x34
#define BEST1700_UART_IMSC   0x38
#define BEST1700_UART_RIS    0x3c
#define BEST1700_UART_MIS    0x40
#define BEST1700_UART_ICR    0x44
#define BEST1700_UART_DMACR  0x48
#define BEST1700_UART_TX_ON  0x101
#define BEST1700_UART_RX_ON  0x201
#define UART_INT_RX (1u << 4)
#define UART_INT_TX (1u << 5)
#define UART_INT_RT (1u << 6)
#define UART_INT_BE (1u << 9)
#define UART_INT_OE (1u << 10)
#define UART_DMA_RT_ENABLE (1u << 15)

static bool uart_dma_timeout_enabled(const Best1700Uart *uart)
{
    return (uart->regs[BEST1700_UART_LCR >> 2] & UART_DMA_RT_ENABLE) &&
           (uart->regs[BEST1700_UART_DMACR >> 2] & 1);
}

static bool uart_rx_enabled(const Best1700Uart *uart)
{
    return (uart->regs[BEST1700_UART_CR >> 2] & BEST1700_UART_RX_ON) ==
           BEST1700_UART_RX_ON;
}

static unsigned uart_fifo_depth(const Best1700Uart *uart)
{
    return (uart->regs[BEST1700_UART_LCR >> 2] & (1u << 4)) ?
           BEST1700_UART_FIFO_DEPTH : 1;
}

bool best1700_uart_dma_rx_pending(const Best1700Uart *uart)
{
    return uart_rx_enabled(uart) && uart->rx_count &&
           (uart->regs[BEST1700_UART_DMACR >> 2] & 1);
}

static void uart_notify_dma(Best1700Uart *uart)
{
    if (uart->dma_notify && best1700_uart_dma_rx_pending(uart)) {
        uart->dma_notify(uart->dma_opaque);
    }
}

static uint32_t uart_pending(const Best1700Uart *uart)
{
    static const unsigned thresholds[] = { 2, 4, 8, 12, 14 };
    unsigned selector = (uart->regs[BEST1700_UART_IFLS >> 2] >> 3) & 7;
    unsigned trigger = uart_fifo_depth(uart) == 1 ? 1 :
                       thresholds[MIN(selector, 4u)];
    uint32_t pending = uart->events;

    if (uart_rx_enabled(uart) && uart->rx_count >= trigger) {
        pending |= UART_INT_RX;
    }
    /* TX completes synchronously, so an enabled transmitter is below every
     * TX watermark. The guest disables its mask when its software queue drains. */
    if ((uart->regs[BEST1700_UART_CR >> 2] & BEST1700_UART_TX_ON) ==
        BEST1700_UART_TX_ON) {
        pending |= UART_INT_TX;
    }
    return pending;
}

static void uart_update_irq(Best1700Uart *uart)
{
    qemu_set_irq(uart->irq, (uart_pending(uart) &
                 uart->regs[BEST1700_UART_IMSC >> 2] & 0x7ff) != 0);
}

static void uart_arm_timeout(Best1700Uart *uart)
{
    uint64_t divisor = (uint64_t)(uart->regs[0x24 >> 2] & 0xffff) * 64 +
                       (uart->regs[0x28 >> 2] & 63);
    unsigned sampling = (uart->regs[0x4c >> 2] & 15) + 1;

    timer_del(uart->rx_timer);
    if (uart_rx_enabled(uart) &&
        (uart->rx_count || (uart_dma_timeout_enabled(uart) &&
                            uart->dma_rx_activity)) &&
        divisor && uart->clock_hz) {
        /* Receive timeout is 32 bit periods. Divisor has six fractional bits. */
        uint64_t ns = DIV_ROUND_UP(32ULL * sampling * divisor * NANOSECONDS_PER_SECOND,
                                  64ULL * uart->clock_hz);
        timer_mod(uart->rx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + ns);
    }
}

static void uart_timeout(void *opaque)
{
    Best1700Uart *uart = opaque;

    if (uart_rx_enabled(uart) &&
        (uart->rx_count || (uart_dma_timeout_enabled(uart) &&
                            uart->dma_rx_activity))) {
        uart->events |= UART_INT_RT;
        uart_update_irq(uart);
    }
}

static void uart_drain_pending(Best1700Uart *uart);

static void uart_push(Best1700Uart *uart, uint16_t byte)
{
    if (!uart_rx_enabled(uart)) {
        return;
    }
    if (uart->rx_count == uart_fifo_depth(uart)) {
        uart->errors |= 8;
        uart->events |= UART_INT_OE;
    } else {
        unsigned tail = (uart->rx_head + uart->rx_count) % BEST1700_UART_FIFO_DEPTH;
        uart->rx_fifo[tail] = byte;
        uart->rx_count++;
        if (byte & (1u << 10)) {
            uart->errors |= 4;
            uart->events |= UART_INT_BE;
        }
        uart->events &= ~UART_INT_RT;
        uart->dma_rx_activity = uart_dma_timeout_enabled(uart);
        uart_arm_timeout(uart);
    }
    uart_update_irq(uart);
    uart_notify_dma(uart);
}

static void uart_drain_pending(Best1700Uart *uart)
{
    while (uart->rx_pending_count && uart_rx_enabled(uart) &&
           uart->rx_count < uart_fifo_depth(uart)) {
        uint8_t byte = uart->rx_pending[uart->rx_pending_head];
        uart->rx_pending_head = (uart->rx_pending_head + 1) %
                                BEST1700_UART_PENDING_DEPTH;
        uart->rx_pending_count--;
        uart_push(uart, byte);
    }
}


/* The host-input path as it was: bytes into the bounded pending queue, drained into the 16-entry FIFO while the guest has the receiver on. */
static void uart_ingest(Best1700Uart *uart, const uint8_t *buf, int size)
{
    for (int i = 0; i < size; i++) {
        if (uart->rx_pending_count == BEST1700_UART_PENDING_DEPTH) {
            uart->errors |= 8;
            uart->events |= UART_INT_OE;
            break;
        }
        unsigned tail = (uart->rx_pending_head + uart->rx_pending_count) %
                        BEST1700_UART_PENDING_DEPTH;
        uart->rx_pending[tail] = buf[i];
        uart->rx_pending_count++;
    }
    uart_drain_pending(uart);
    qemu_chr_fe_accept_input(&uart->chr);
}

/* ---- H75: AP UART0 console harness (OURS_UART0_CONSOLE, OURS_UART0_SCRIPT, OURS_UART0_LOG), default off ----
 * HARNESS ASSUMPTION H75: off unless one of the three variables is non-empty; with all of them unset nothing below runs
 * (u0.uart stays NULL, no timer, no file) and the model behaves exactly as before. When on:
 *  - one virtual-clock timer fires on every whole virtual millisecond (the tick, HARNESS: a harness choice; the number is the unit of the script times);
 *  - the transcript log (OURS_UART0_LOG) records the transmitted bytes of the guest console with their virtual time and the bytes delivered to the receiver;
 *  - OURS_UART0_SCRIPT delivers fixed text into the receive path at fixed ticks (syntax and rules: ours_uart0_core.h);
 *  - OURS_UART0_CONSOLE=1 stages what the host chardev (-serial pty / unix socket) sends and delivers it at the next tick, so that host-typed input too
 *    arrives at a logged tick and a recorded session can be replayed from the log. Host bytes are never pushed straight into the model in this mode.
 * Not established: whether the guest receive path (DMA from UART0, request 4) hands the delivered bytes to the guest shell; that is what a probe run tests.
 * The state lives in this file only (not in Best1700Uart, so the S4 tables do not change) and is NOT part of the snapshot: a snapshot save or load with any
 * of the variables set is refused (s4_snapshot.c, s4_fault_or_die). */
static struct {
    Best1700Uart *uart;                       /* the AP UART0 (NULL = off) */
    bool console;                             /* OURS_UART0_CONSOLE=1 */
    QEMUTimer *tick;
    FILE *log;
    Notifier exit;
    U0Script script;
    U0Chunk chunk;
    uint8_t stage[U0_STAGE_MAX];              /* host bytes waiting for the next tick */
    uint32_t nstage;
} u0;

static void u0_log_line(const char *line, size_t len)
{
    if (u0.log && len) {
        fwrite(line, 1, len, u0.log);
        fflush(u0.log);
    }
}

static void u0_flush_tx(void)
{
    char line[U0_LINE_MAX];

    if (u0.chunk.n) {
        u0_log_line(line, u0_fmt_tx(line, sizeof(line), &u0.chunk));
        u0.chunk.n = 0;
    }
}

/* One transmitted byte (called from the data-register write, with the transmitter on and no loopback). */
static void u0_tx(uint8_t byte)
{
    if (u0_chunk_add(&u0.chunk, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), byte)) {
        u0_flush_tx();
    }
}

static void u0_deliver(int64_t tick_ms, const uint8_t *b, uint32_t n)
{
    char line[U0_LINE_MAX];

    u0_flush_tx();                            /* the log keeps transmit and receive in the order they happened */
    u0_log_line(line, u0_fmt_rx(line, sizeof(line), tick_ms, b, n));
    uart_ingest(u0.uart, b, n);
}

static void u0_tick(void *opaque)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    u0_flush_tx();
    while (u0_script_due(&u0.script, now)) {
        const U0Entry *e = &u0.script.e[u0.script.next++];

        if (e->ms < u0_tick_index(now)) {
            fprintf(stderr, "ours-uart0: script entry %u (%lld ms) delivered late at tick %lld\n",
                    u0.script.next - 1, (long long)e->ms, (long long)u0_tick_index(now));
        }
        u0_deliver(u0_tick_index(now), u0.script.data + e->off, e->len);
    }
    if (u0.nstage) {
        uint32_t off = 0;

        while (off < u0.nstage) {
            uint32_t n = MIN(u0.nstage - off, U0_MAX_ENTRY_BYTES);

            u0_deliver(u0_tick_index(now), u0.stage + off, n);
            off += n;
        }
        u0.nstage = 0;
        qemu_chr_fe_accept_input(&u0.uart->chr);   /* the staging buffer has room again */
    }
    timer_mod(u0.tick, u0_tick_next_ns(now));
}

static void u0_exit(Notifier *n, void *data)
{
    u0_flush_tx();
    if (u0.log) {
        fclose(u0.log);
        u0.log = NULL;
    }
}

static int uart_can_receive(void *opaque)
{
    Best1700Uart *uart = opaque;

    if (uart == u0.uart) {
        /* Harness console: no tick-less host path. Console mode takes what fits the staging buffer; a script-only run takes nothing (the host
         * stream waits in the chardev), so that nothing outside the script can reach the receiver. */
        return u0.console ? (int)(U0_STAGE_MAX - u0.nstage) : 0;
    }
    /* The host callback may deliver a whole line even when the guest UART
     * FIFO is disabled or currently full. Keep bounded pending input so
     * command and modem streams are drained in guest order instead of
     * dropping the tail of a burst. */
    return BEST1700_UART_PENDING_DEPTH - uart->rx_pending_count;
}

static void uart_receive(void *opaque, const uint8_t *buf, int size)
{
    Best1700Uart *uart = opaque;

    if (uart == u0.uart) {
        uint32_t n = MIN((uint32_t)size, U0_STAGE_MAX - u0.nstage);

        if (u0.console) {                     /* uart_can_receive bounds size; the MIN is for a caller that ignores it */
            memcpy(u0.stage + u0.nstage, buf, n);
            u0.nstage += n;
        }
        return;
    }
    uart_ingest(uart, buf, size);
}

void best1700_uart_console_attach(Best1700Uart *uart)
{
    const char *con = getenv("OURS_UART0_CONSOLE");
    const char *scr = getenv("OURS_UART0_SCRIPT");
    const char *log = getenv("OURS_UART0_LOG");
    char err[160];

    if (!(con && *con) && !(scr && *scr) && !(log && *log)) {
        return;
    }
    if (con && *con && strcmp(con, "1") != 0) {
        error_report("OURS_UART0_CONSOLE must be exactly 1, got '%s'", con);
        exit(1);
    }
    if (!icount_enabled()) {
        error_report("OURS_UART0_CONSOLE/SCRIPT/LOG need -icount: the tick, the script times and the log times are virtual-clock times");
        exit(1);
    }
    u0.console = con && *con;
    if (u0.console && !qemu_chr_fe_backend_connected(&uart->chr)) {
        error_report("OURS_UART0_CONSOLE=1 needs a chardev on the first -serial (for example -serial pty or -serial unix:<path>,server=on,wait=off)");
        exit(1);
    }
    if (scr && *scr && u0_script_parse(scr, &u0.script, err, sizeof(err)) != 0) {
        error_report("OURS_UART0_SCRIPT: %s", err);
        exit(1);
    }
    if (log && *log) {
        u0.log = fopen(log, "w");
        if (!u0.log) {
            error_report("OURS_UART0_LOG: cannot open the log file for writing");
            exit(1);
        }
        u0_log_line(U0_LOG_HEADER, strlen(U0_LOG_HEADER));
    }
    u0.uart = uart;
    u0.exit.notify = u0_exit;
    qemu_add_exit_notifier(&u0.exit);
    u0.tick = timer_new_ns(QEMU_CLOCK_VIRTUAL, u0_tick, NULL);
    timer_mod(u0.tick, u0_tick_next_ns(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)));
    fprintf(stderr, "ours-uart0: armed console=%d script_entries=%u log=%d tick_ns=%lld (HARNESS ASSUMPTION H75)\n",
            u0.console, u0.script.n, u0.log != NULL, (long long)U0_TICK_NS);
}

static void uart_event(void *opaque, QEMUChrEvent event)
{
    if (event == CHR_EVENT_BREAK) {
        uart_push(opaque, 1u << 10);
    }
}

static uint64_t best1700_uart_read(void *opaque, hwaddr address,
                                   unsigned size)
{
    Best1700Uart *uart = opaque;
    uint32_t value = 0;

    if (address < uart->size && !(address & 3) &&
        size <= sizeof(value)) {
        if (address == BEST1700_UART_DATA) {
            if (uart->rx_count) {
                value = uart->rx_fifo[uart->rx_head];
                uart->rx_head = (uart->rx_head + 1) % BEST1700_UART_FIFO_DEPTH;
                uart->rx_count--;
                uart_drain_pending(uart);
                /* DMA idle detection follows serial ingress even after DMA
                 * drains the FIFO. Data reads must not postpone that edge. */
                if (!uart_dma_timeout_enabled(uart)) {
                    uart->events &= ~UART_INT_RT;
                    uart_arm_timeout(uart);
                }
                uart_update_irq(uart);
                qemu_chr_fe_accept_input(&uart->chr);
            }
        } else if (address == BEST1700_UART_STATUS) {
            value = 0x81 | (!uart->rx_count ? 0x10 : 0) |
                    (uart->rx_count == uart_fifo_depth(uart) ? 0x40 : 0);
        } else if (address == BEST1700_UART_RSR) {
            value = uart->errors;
        } else if (address == BEST1700_UART_RIS) {
            value = uart_pending(uart);
        } else if (address == BEST1700_UART_MIS) {
            value = uart_pending(uart) & uart->regs[BEST1700_UART_IMSC >> 2];
        } else if (address == BEST1700_UART_ICR) {
            value = 0;
        } else {
            value = uart->regs[address >> 2];
        }
        uart->reads++;
        if (uart->reads <= 32) {
            qemu_log_mask(LOG_UNIMP,
                          "best1700 %s read offset=0x%03" HWADDR_PRIx
                          " value=0x%08" PRIx32 " pc=0x%08" PRIx32 "\n",
                          uart->name, address, value,
                          uart->pc ? *uart->pc : 0);
        }
    }
    if (size == 1) {
        return (value >> ((address & 3) * 8)) & 0xff;
    }
    if (size == 2) {
        return (value >> ((address & 2) * 8)) & 0xffff;
    }
    return value;
}

static void best1700_uart_write(void *opaque, hwaddr address,
                                uint64_t value, unsigned size)
{
    Best1700Uart *uart = opaque;
    uint32_t mask;
    unsigned shift;

    if (address >= uart->size || (address & 3) || size > sizeof(uint32_t)) {
        return;
    }
    if (address == BEST1700_UART_DATA) {
        if ((uart->regs[BEST1700_UART_CR >> 2] & BEST1700_UART_TX_ON) ==
            BEST1700_UART_TX_ON) {
            /* DR transmits only the low byte, including word/DMA writes.
             * Complete TX synchronously before reporting an empty FIFO. */
            uint8_t byte = value;

            if (uart->regs[BEST1700_UART_CR >> 2] & (1u << 7)) {
                uart_push(uart, byte);
            } else {
                if (unlikely(uart == u0.uart)) {
                    u0_tx(byte);              /* H75: transcript of the console output */
                }
                qemu_chr_fe_write_all(&uart->chr, &byte, 1);
            }
        }
    } else if (address == BEST1700_UART_RSR) {
        uart->errors = 0;
    } else if (address == BEST1700_UART_ICR) {
        uart->events &= ~value;
        if (value & UART_INT_RT) {
            uart->dma_rx_activity = false;
            uart_arm_timeout(uart);
        }
    } else if (address != BEST1700_UART_STATUS &&
               address != BEST1700_UART_RIS &&
               address != BEST1700_UART_MIS) {
        shift = (address & 3) * 8;
        mask = size == 1 ? 0xffu : size == 2 ? 0xffffu : 0xffffffffu;
        uint32_t previous = uart->regs[address >> 2];
        uart->regs[address >> 2] =
            (uart->regs[address >> 2] & ~(mask << shift)) |
            (((uint32_t)value & mask) << shift);
        if (address == BEST1700_UART_LCR &&
            ((previous ^ uart->regs[address >> 2]) & (1u << 4))) {
            uart->rx_count = uart->rx_head = 0;
            uart->dma_rx_activity = false;
            uart->events &= ~UART_INT_RT;
        }
        if (address == BEST1700_UART_CR || address == BEST1700_UART_LCR ||
            address == BEST1700_UART_DMACR || address == 0x24 ||
            address == 0x28 || address == 0x4c) {
            if (!uart_rx_enabled(uart)) {
                uart->events &= ~UART_INT_RT;
                uart->dma_rx_activity = false;
            }
            if (!uart_dma_timeout_enabled(uart)) {
                uart->dma_rx_activity = false;
            }
            uart_arm_timeout(uart);
            uart_drain_pending(uart);
            qemu_chr_fe_accept_input(&uart->chr);
        }
    }
    uart_update_irq(uart);
    if (address == BEST1700_UART_DMACR || address == BEST1700_UART_CR) {
        uart_notify_dma(uart);
    }
    uart->writes++;
    if (uart->writes <= 32) {
        qemu_log_mask(LOG_UNIMP,
                      "best1700 %s write offset=0x%03" HWADDR_PRIx
                      " value=0x%08" PRIx64 " pc=0x%08" PRIx32 "\n",
                      uart->name, address, value,
                      uart->pc ? *uart->pc : 0);
    }
}

static const MemoryRegionOps best1700_uart_ops = {
    .read = best1700_uart_read,
    .write = best1700_uart_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
};

void best1700_uart_init(Best1700Uart *uart, Object *owner,
                        const char *name, unsigned size,
                        const uint32_t *pc)
{
    memset(uart, 0, sizeof(*uart));
    uart->size = size;
    uart->name = g_strdup(name);
    uart->pc = pc;
    uart->regs = g_new0(uint32_t, size / sizeof(uint32_t));
    uart->rx_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, uart_timeout, uart);
    best1700_uart_reset(uart);
    memory_region_init_io(&uart->region, owner, &best1700_uart_ops, uart,
                          name, size);
}

void best1700_uart_add(Best1700Uart *uart, MemoryRegion *space,
                       hwaddr base, int priority)
{
    memory_region_add_subregion_overlap(space, base, &uart->region,
                                        priority);
}

void best1700_uart_reset(Best1700Uart *uart)
{
    /* Reset guest-visible state while keeping the connected host stream. */
    memset(uart->regs, 0, uart->size);
    uart->regs[0x4c >> 2] = 15; /* Default 16x oversampling. */
    timer_del(uart->rx_timer);
    uart->rx_count = uart->rx_head = 0;
    uart->rx_pending_head = uart->rx_pending_count = 0;
    uart->dma_rx_activity = false;
    uart->events = uart->errors = 0;
    uart->reads = 0;
    uart->writes = 0;
    uart_update_irq(uart);
}

void best1700_uart_set_pc(Best1700Uart *uart, const uint32_t *pc)
{
    uart->pc = pc;
}

void best1700_uart_set_chardev(Best1700Uart *uart, Chardev *chr)
{
    qemu_chr_fe_init(&uart->chr, chr, &error_fatal);
    qemu_chr_fe_set_handlers(&uart->chr, uart_can_receive, uart_receive,
                            uart_event, NULL, uart, NULL, true);
}

void best1700_uart_set_irq(Best1700Uart *uart, qemu_irq irq)
{
    uart->irq = irq;
    uart_update_irq(uart);
}

void best1700_uart_set_clock(Best1700Uart *uart, uint32_t frequency)
{
    uart->clock_hz = frequency;
    uart_arm_timeout(uart);
}

void best1700_uart_set_dma_notify(Best1700Uart *uart,
                                 void (*notify)(void *), void *opaque)
{
    uart->dma_notify = notify;
    uart->dma_opaque = opaque;
    uart_notify_dma(uart);
}
