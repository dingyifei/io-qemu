/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ours: opt-in GPU detectors "junk" (H92) and "stale" (H93). See miband_gpu_detect.h for the model.
 * All state is static here (no MiBandGpu fields, no snapshot change). Window addresses come only from the switches.
 *
 * Threading: the hooks run in the vCPU that submits to the GPU (MMIO write) or writes the SCB cache registers
 * (armv7m_nvic write_is_nop path, which runs before the BQL is taken). No lock is taken: setup refuses to start when
 * TCG runs one thread per vCPU (MTTCG, the default without -icount), so all hooks run on the one round-robin thread.
 * Setup also refuses MIBAND_GPU_VERIFY=1 (its restore of the target is not a GPU write the shadow could follow).
 */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "hw/core/cpu.h"
#include "hw/intc/armv7m_nvic.h"
#include "miband_gpu_detect.h"

bool miband_gpu_det_active;

#define DET_DETAIL_MAX 200
#define LINE 32u

static uint8_t *(*det_resolve)(void *, uint32_t, size_t, bool);
static void *det_opaque;

typedef struct DetWindow {
    bool on, ready;
    uint32_t addr, len;
    uint8_t *host;
    int64_t ready_ns;
    unsigned resolve_fail;
    unsigned fail_submit;       /* submits + 1 at the last failed resolve: retried at most once per submit */
} DetWindow;

static DetWindow junk, stale;
static uint8_t *shadow;
static unsigned junk_run_need = 8;
static int det_core;
static unsigned submits;

enum { K_JUNK, K_STALE, K_TARGET, K_INVAL, K_N };
static const char *const kind_name[K_N] = { "junk", "stale", "stale-target", "inval-drop" };
static uint64_t flags[K_N];
static GHashTable *line_counts;        /* line offset -> unsigned[K_N] */

/* junk run state: consecutive noise-equal texel reads; an immediate re-read of the same byte is not counted, so point, linear,
 * bilinear and scaled sampling (which repeat or revisit texels) all build runs; any read that is not noise ends it */
static int64_t run_last = -1;
static unsigned run_len;
static bool run_flagged;
static bool det_paused;

/* cache-op census: per core, per SCB offset (0xf50..0xf78), and per 16 KiB block of MVA ops */
#define NCORE 8
static uint64_t op_count[NCORE][16];
static GHashTable *op_blocks;          /* (core << 18 | mva >> 14) -> count */
static uint64_t ops_unresolved;
/* coverage: what the detectors actually looked at */
static uint64_t cov_junk_texels, cov_junk_noise, cov_junk_fills, cov_stale_src, cov_target, cov_gpu_written, cov_line_sync, cov_line_inval, cov_setway;

static double virt_ms(void)
{
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e6;
}

static uint8_t noise(uint32_t address)
{
    uint32_t h = address * 2654435761u;      /* Knuth's multiplicative hash, then a murmur3-style finaliser */
    uint8_t b;

    h ^= h >> 15;
    h *= 2246822507u;
    b = h >> 24;
    return b == 0 ? 0x5a : b == 0xff ? 0xa5 : b;
}

static bool parse_window(const char *name, DetWindow *w)
{
    const char *v = g_getenv(name), *v2;
    char *end;
    unsigned long long a, l;

    if (!v || !*v) {
        return false;
    }
    a = strtoull(v, &end, 0);
    if (end == v || *end != ':') {
        goto bad;
    }
    v2 = end + 1;
    l = strtoull(v2, &end, 0);
    if (end == v2 || *end || !l || a > UINT32_MAX || l > (256u << 20) || a + l > (1ull << 32) || ((a & (LINE - 1)) && w == &stale)) {
        goto bad;
    }
    w->on = true;
    w->addr = a;
    w->len = l;
    return true;
bad:
    error_report("%s=%s refused: want ADDR:LEN (LEN 1..256 MiB%s)", name, v,
                 w == &stale ? ", ADDR 32-byte aligned" : "");
    exit(1);
}

static bool window_ready(DetWindow *w)
{
    DetWindow *other;

    if (w->ready) {
        return true;
    }
    if (!w->on || !det_resolve || w->fail_submit == submits + 1) {
        return false;
    }
    /* the junk window is written (noise fill), so it must resolve as writable RAM: a ROM or flash window never does */
    w->host = det_resolve(det_opaque, w->addr, w->len, w == &junk);
    if (!w->host) {
        w->resolve_fail++;
        w->fail_submit = submits + 1;
        return false;
    }
    other = w == &stale ? &junk : &stale;
    if (other->ready && (uintptr_t)w->host < (uintptr_t)other->host + other->len &&
        (uintptr_t)other->host < (uintptr_t)w->host + w->len) {
        error_report("gpu-detect: the OURS_GPUDET_JUNK and OURS_GPUDET_STALE windows are the same memory "
                     "(two aliases of one RAM range): refused");
        exit(1);
    }
    w->ready = true;
    w->ready_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (w == &stale) {
        shadow = g_malloc(w->len);
        memcpy(shadow, w->host, w->len);
    }
    fprintf(stderr, "gpu-detect: %s window %#x+%#x resolved at virt_ms=%.3f\n",
            w == &stale ? "stale" : "junk", w->addr, w->len, w->ready_ns / 1e6);
    return true;
}

static unsigned *line_slot(uint32_t off)
{
    gpointer key = GUINT_TO_POINTER((off / LINE) + 1);
    unsigned *c = g_hash_table_lookup(line_counts, key);

    if (!c) {
        c = g_new0(unsigned, K_N);
        g_hash_table_insert(line_counts, key, c);
    }
    return c;
}

static void resync(uint32_t off, uint32_t bytes)
{
    uint32_t start = off & ~(LINE - 1);
    uint32_t end = MIN(((uint64_t)off + bytes + LINE - 1) & ~(uint64_t)(LINE - 1), stale.len);   /* the last line may be cut by the window end */

    if (end <= start) {
        end = MIN(start + LINE, stale.len);
    }
    memcpy(shadow + start, stale.host + start, end - start);
}

static void flag_stale(int kind, uint32_t off, uint8_t ram, uint8_t dram)
{
    unsigned *c = line_slot(off);

    c[kind]++;
    flags[kind]++;
    if (flags[kind] <= DET_DETAIL_MAX) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "gpu-detect guest error: %s submit=%u virt_ms=%.3f addr=%#x line=%#x ram=%02x dram=%02x line_repeat=%u (%s)\n",
                      kind_name[kind], submits, virt_ms(), stale.addr + off, (stale.addr + off) & ~(LINE - 1), ram, dram,
                      c[kind],
                      kind == K_STALE ? "GPU source byte differs from DRAM: written to the cacheable alias, not cleaned" :
                      kind == K_TARGET ? "GPU blend reads a destination byte that differs from DRAM" :
                      "invalidate discards a CPU or DMA write not yet in DRAM");
    }
}

static void check_bytes(int kind, const uint8_t *p, unsigned bytes)
{
    uint32_t off = p - stale.host;
    unsigned k;

    for (k = 0; k < bytes && off + k < stale.len; k++) {
        if (p[k] != shadow[off + k]) {
            flag_stale(kind, off + k, p[k], shadow[off + k]);
            resync(off, bytes);
            return;
        }
    }
}

static bool in_window(const DetWindow *w, const uint8_t *p)
{
    return w->ready && (uintptr_t)p >= (uintptr_t)w->host && (uintptr_t)p - (uintptr_t)w->host < w->len;
}

void miband_gpu_det_pause(bool on)
{
    det_paused = on;
}

void miband_gpu_det_source(const uint8_t *p, unsigned bytes, int x, int y)
{
    if (det_paused) {
        return;
    }
    if (junk.on && window_ready(&junk) && in_window(&junk, p)) {
        uint32_t off = p - junk.host;
        bool match = true;
        unsigned k;

        cov_junk_texels++;

        for (k = 0; k < bytes && off + k < junk.len; k++) {
            if (p[k] != noise(junk.addr + off + k)) {
                match = false;
                break;
            }
        }
        if (match) {
            cov_junk_noise++;
        }
        if (!match) {
            run_len = 0;
            run_last = -1;
            run_flagged = false;
        } else if ((int64_t)off != run_last) {
            run_len++;
            run_last = off;
            if (run_len >= junk_run_need && !run_flagged) {
                run_flagged = true;
                flags[K_JUNK]++;
                if (flags[K_JUNK] <= DET_DETAIL_MAX) {
                    qemu_log_mask(LOG_GUEST_ERROR,
                                  "gpu-detect guest error: junk submit=%u virt_ms=%.3f addr=%#x x=%d y=%d run=%u "
                                  "(GPU samples bytes the guest did not write since the last submission)\n",
                                  submits, virt_ms(), junk.addr + off, x, y, run_len);
                }
            }
        }
    }
    if (stale.on && window_ready(&stale) && in_window(&stale, p)) {
        cov_stale_src += bytes;
        check_bytes(K_STALE, p, bytes);
    }
}

void miband_gpu_det_target_read(const uint8_t *p, unsigned bytes)
{
    if (stale.on && window_ready(&stale) && in_window(&stale, p)) {
        cov_target += bytes;
        check_bytes(K_TARGET, p, bytes);
    }
}

void miband_gpu_det_target_written(const uint8_t *p, unsigned bytes)
{
    if (in_window(&stale, p)) {
        uint32_t off = p - stale.host;

        cov_gpu_written += bytes;
        memcpy(shadow + off, p, MIN(bytes, stale.len - off));
    }
}

void miband_gpu_det_submit_end(uint32_t cmd_address)
{
    submits++;
    run_len = 0;
    run_last = -1;
    run_flagged = false;
    if (junk.on && window_ready(&junk)) {
        uint32_t i;

        for (i = 0; i < junk.len; i++) {
            junk.host[i] = noise(junk.addr + i);
        }
        cov_junk_fills++;
    }
}

static void det_cache_op(int cpu, uint32_t offset, uint32_t value)
{
    unsigned slot = (offset - 0xf50) / 4;
    uint32_t line, off, i;

    if (cpu >= 0 && cpu < NCORE && slot < 16) {
        op_count[cpu][slot]++;
        if (offset == 0xf58 || offset == 0xf5c || offset == 0xf64 || offset == 0xf68 || offset == 0xf70) {
            gpointer key = GUINT_TO_POINTER(((uint32_t)cpu << 18 | value >> 14) + 1);

            g_hash_table_insert(op_blocks, key,
                                GSIZE_TO_POINTER(GPOINTER_TO_SIZE(g_hash_table_lookup(op_blocks, key)) + 1));
        }
    }
    if (cpu != det_core || !stale.on) {
        return;
    }
    if (!window_ready(&stale)) {
        ops_unresolved++;
        return;
    }
    switch (offset) {
    case 0xf64: /* DCCMVAU */
    case 0xf68: /* DCCMVAC */
    case 0xf70: /* DCCIMVAC */
    case 0xf5c: /* DCIMVAC */
        line = value & ~(LINE - 1);
        if (line < stale.addr || line - stale.addr >= stale.len) {
            return;
        }
        off = line - stale.addr;
        if (offset == 0xf5c) {
            cov_line_inval++;
        } else {
            cov_line_sync++;
        }
        if (offset == 0xf5c && memcmp(shadow + off, stale.host + off, MIN(LINE, stale.len - off))) {
            for (i = 0; i < LINE && off + i < stale.len; i++) {
                if (shadow[off + i] != stale.host[off + i]) {
                    flag_stale(K_INVAL, off + i, stale.host[off + i], shadow[off + i]);
                    break;
                }
            }
        }
        memcpy(shadow + off, stale.host + off, MIN(LINE, stale.len - off));
        return;
    case 0xf60: /* DCISW: every differing line is an invalidate drop */
        for (off = 0; off < stale.len; off += LINE) {
            uint32_t n = MIN(LINE, stale.len - off);

            if (memcmp(shadow + off, stale.host + off, n)) {
                for (i = 0; i < n; i++) {
                    if (shadow[off + i] != stale.host[off + i]) {
                        flag_stale(K_INVAL, off + i, stale.host[off + i], shadow[off + i]);
                        break;
                    }
                }
            }
        }
        /* fall through */
    case 0xf6c: /* DCCSW */
    case 0xf74: /* DCCISW: a pass is one write in this emulator (its CCSIDR describes one line); taken as a full clean */
        memcpy(shadow, stale.host, stale.len);
        cov_setway++;
        return;
    default:
        return;
    }
}

static gint cmp_desc(gconstpointer a, gconstpointer b)
{
    const uint64_t *x = a, *y = b;
    return x[1] < y[1] ? 1 : x[1] > y[1] ? -1 : 0;
}

static void det_summary(void)
{
    static const char *const opn[16] = { "ICIALLU", "?f54", "ICIMVAU", "DCIMVAC", "DCISW", "DCCMVAU", "DCCMVAC", "DCCSW",
                                         "DCCIMVAC", "DCCISW", "BPIALL", "?f7c", "?", "?", "?", "?" };
    GHashTableIter it;
    gpointer k, v;
    GArray *a;
    int c, s, kind;
    guint i;

    fprintf(stderr, "gpu-detect summary: submits=%u junk_window=%s%#x+%#x stale_window=%s%#x+%#x core=%d run=%u "
            "(junk run = consecutive noise-equal texel reads, immediate repeats not counted, any sampling)\n",
            submits, junk.on ? "" : "off:", junk.addr, junk.len, stale.on ? "" : "off:", stale.addr, stale.len, det_core,
            junk_run_need);
    fprintf(stderr, "gpu-detect summary: resolve junk ready=%d at_ms=%.3f fails=%u; stale ready=%d at_ms=%.3f fails=%u; "
            "core ops before stale resolve=%" PRIu64 "\n", junk.ready, junk.ready_ns / 1e6, junk.resolve_fail,
            stale.ready, stale.ready_ns / 1e6, stale.resolve_fail, ops_unresolved);
    fprintf(stderr, "gpu-detect summary: coverage junk: fills=%" PRIu64 " texels_checked=%" PRIu64 " texels_equal_to_noise=%" PRIu64
            "; stale: source_bytes_checked=%" PRIu64 " target_bytes_checked=%" PRIu64 " gpu_bytes_written=%" PRIu64
            " line_cleans_in_window=%" PRIu64 " line_invalidates_in_window=%" PRIu64 " setway_full_syncs=%" PRIu64 "\n",
            cov_junk_fills, cov_junk_texels, cov_junk_noise, cov_stale_src, cov_target, cov_gpu_written, cov_line_sync,
            cov_line_inval, cov_setway);
    for (kind = 0; kind < K_N; kind++) {
        fprintf(stderr, "gpu-detect summary: flags %s=%" PRIu64 " (detail lines %u)\n", kind_name[kind], flags[kind],
                (unsigned)MIN(flags[kind], DET_DETAIL_MAX));
    }
    if (line_counts && g_hash_table_size(line_counts)) {
        a = g_array_new(false, false, sizeof(uint64_t) * 2);
        g_hash_table_iter_init(&it, line_counts);
        while (g_hash_table_iter_next(&it, &k, &v)) {
            unsigned *cnt = v;
            uint64_t e[2] = { GPOINTER_TO_UINT(k) - 1, (uint64_t)cnt[1] + cnt[2] + cnt[3] };
            g_array_append_val(a, e);
        }
        g_array_sort(a, cmp_desc);
        fprintf(stderr, "gpu-detect summary: %u lines flagged; top lines (addr stale/stale-target/inval-drop):",
                a->len);
        for (i = 0; i < MIN(a->len, 20); i++) {
            uint64_t *e = (uint64_t *)a->data + i * 2;
            unsigned *cnt = g_hash_table_lookup(line_counts, GUINT_TO_POINTER((uint32_t)e[0] + 1));
            fprintf(stderr, " %#x:%u/%u/%u", stale.addr + (uint32_t)e[0] * LINE, cnt[1], cnt[2], cnt[3]);
        }
        fprintf(stderr, "\n");
        g_array_free(a, true);
    }
    for (c = 0; c < NCORE; c++) {
        uint64_t t = 0;
        for (s = 0; s < 16; s++) {
            t += op_count[c][s];
        }
        if (!t) {
            continue;
        }
        fprintf(stderr, "gpu-detect summary: core %d cache ops:", c);
        for (s = 0; s < 16; s++) {
            if (op_count[c][s]) {
                fprintf(stderr, " %s=%" PRIu64, opn[s], op_count[c][s]);
            }
        }
        fprintf(stderr, "\n");
        a = g_array_new(false, false, sizeof(uint64_t) * 2);
        g_hash_table_iter_init(&it, op_blocks);
        while (g_hash_table_iter_next(&it, &k, &v)) {
            uint32_t key = GPOINTER_TO_UINT(k) - 1;
            if ((int)(key >> 18) == c) {
                uint64_t e[2] = { (uint64_t)(key & 0x3ffff) << 14, GPOINTER_TO_SIZE(v) };
                g_array_append_val(a, e);
            }
        }
        g_array_sort(a, cmp_desc);
        fprintf(stderr, "gpu-detect summary: core %d top 16 KiB blocks of MVA ops:", c);
        for (i = 0; i < MIN(a->len, 6); i++) {
            uint64_t *e = (uint64_t *)a->data + i * 2;
            fprintf(stderr, " %#010" PRIx64 ":%" PRIu64, e[0], e[1]);
        }
        fprintf(stderr, "\n");
        g_array_free(a, true);
    }
}

void miband_gpu_det_setup(uint8_t *(*resolve)(void *, uint32_t, size_t, bool), void *opaque)
{
    const char *r = g_getenv("OURS_GPUDET_JUNK_RUN"), *c = g_getenv("OURS_GPUDET_CORE");
    bool j = parse_window("OURS_GPUDET_JUNK", &junk);
    bool s = parse_window("OURS_GPUDET_STALE", &stale);
    char *end;
    unsigned long n;

    if (!j && !s) {
        return;                         /* default: nothing installed */
    }
    if (qemu_tcg_mttcg_enabled()) {
        error_report("gpu-detect: OURS_GPUDET_* needs single-threaded TCG (-icount, or -accel tcg,thread=single): "
                     "refused");
        exit(1);
    }
    if (g_strcmp0(g_getenv("MIBAND_GPU_VERIFY"), "1") == 0) {
        error_report("gpu-detect: OURS_GPUDET_* cannot be combined with MIBAND_GPU_VERIFY=1: refused");
        exit(1);
    }
    if (j && s && (uint64_t)junk.addr < (uint64_t)stale.addr + stale.len &&
        (uint64_t)stale.addr < (uint64_t)junk.addr + junk.len) {
        error_report("OURS_GPUDET_JUNK and OURS_GPUDET_STALE windows overlap: refused");
        exit(1);
    }
    if (r && *r) {
        n = strtoul(r, &end, 0);
        if (*end || n < 1 || n > 1024) {
            error_report("OURS_GPUDET_JUNK_RUN=%s refused (1..1024)", r);
            exit(1);
        }
        junk_run_need = n;
    }
    if (c && *c) {
        n = strtoul(c, &end, 0);
        if (*end || n >= NCORE) {
            error_report("OURS_GPUDET_CORE=%s refused (0..%d)", c, NCORE - 1);
            exit(1);
        }
        det_core = n;
    }
    det_resolve = resolve;
    det_opaque = opaque;
    line_counts = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
    op_blocks = g_hash_table_new(g_direct_hash, g_direct_equal);
    armv7m_nvic_cache_op_hook = det_cache_op;
    miband_gpu_det_active = true;
    fprintf(stderr, "gpu-detect: on; junk %s %#x+%#x run %u; stale %s %#x+%#x core %d\n", j ? "on" : "off", junk.addr,
            junk.len, junk_run_need, s ? "on" : "off", stale.addr, stale.len, det_core);
    atexit(det_summary);
}
