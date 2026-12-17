/* S4 (EMU-ONLY, off by default): boot-snapshot support for the best1700 machine. SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The machine's devices carry no VMState.  This file adds ONE migration section ("s4") made of named items.  Each item is a
 * deterministic byte serialisation of device state: plain-data byte ranges of device structs (tables generated from clang record
 * layouts, see scripts/s4-tables), QEMUTimer/ptimer states, owned heap register arrays, and custom handlers registered by the
 * devices (statics, NAND pages, ...).  The memory-map state of every MemoryRegion is saved too.  RAM, CPUs, NVIC, icount clock
 * come from QEMU's own migration.
 *
 * Switches (all off by default, nothing changes unless OURS_S4 is set):
 *   OURS_S4=1                 register the section, unblock the unmigratable test devices
 *   OURS_S4_STOP_AT=<ms,..>   vm_stop() when the virtual clock reaches each time (then drive "migrate" over QMP)
 *   OURS_S4_QUIT_AT=<ms>      clean shutdown request at that virtual time
 *   OURS_S4_SAVE_AT=<ms>:<path>  synchronous snapshot written from inside the virtual-clock timer callback (the vCPU thread, between
 *                             round-robin slices): no vm_stop, the run continues.  "<ms>:none" only installs the timer (control runs).
 *                             Files <path>.dev (device state) and <path>.ram (non-zero RAM pages).
 *   OURS_S4_LOAD=<path>       load <path>.dev/.ram at the first vm_start instead of booting on; the SAVE_AT timers are not installed
 *   OURS_S4_DIGEST_AT=<ms,..> print per-item state digests (stderr lines "s4dg:") at those virtual times (stops + resumes the VM)
 *   OURS_S4_DIGEST_AT_STOP=1  digest when stopped by OURS_S4_STOP_AT;  OURS_S4_DIGEST_ON_LOAD=1  digest at the first resume (after a load)
 */
#include "qemu/osdep.h"
#include <math.h>
#include "qemu/timer.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/error-report.h"
#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "qapi/error.h"
#include "migration/register.h"
#include "migration/vmstate.h"
#include "migration/qemu-file.h"
#include "migration/savevm.h"
#include "migration/global_state.h"
#include "io/channel-file.h"
#include "hw/core/cpu.h"
#include "io/channel-buffer.h"
#include "sysemu/runstate.h"
#include "sysemu/cpus.h"
#include "sysemu/cpu-timers.h"
#include "exec/memory.h"
#include "exec/cpu-common.h"
#include "exec/ours-cov.h"
#include "hw/ptimer.h"
#include "hw/qdev-core.h"
#include "hw/arm/armv7m.h"
#include "qom/object.h"
#include "s4_snapshot.h"
#include "s4_guard.h"
#include "s4_codeid.h"
#include "ours_live.h"
#include "qemu-version.h"
#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <crt_externs.h>
#endif

#define S4_MAGIC 0x53345631u /* "S4V1" */

struct S4IO {
    bool load;
    GByteArray *w;
    const uint8_t *r;
    size_t rn, rpos;
    bool err;
};

typedef struct S4Item {
    char *name;
    S4Fn fn;
    void *opaque;
} S4Item;

static void s4_do_save(const char *path);
static void s4_save_install(void);
static GPtrArray *s4_items;
static bool s4_registered;
static void *s4_machine;

bool s4_enabled(void)
{
    const char *e = getenv("OURS_S4");
    return e && *e && strcmp(e, "0") != 0;
}

bool s4_loading(const S4IO *io)
{
    return io->load;
}

void s4_xfer(S4IO *io, void *p, size_t n)
{
    if (!n) {
        return;
    }
    if (io->load) {
        if (io->rpos + n > io->rn) {
            io->err = true;
            memset(p, 0, n);
            return;
        }
        memcpy(p, io->r + io->rpos, n);
        io->rpos += n;
    } else {
        g_byte_array_append(io->w, p, n);
    }
}

static void s4_xfer_i64(S4IO *io, int64_t *v)
{
    s4_xfer(io, v, sizeof(*v));
}

/* On load, virtual-clock timers are not armed one by one (the items are read in registration order, which is not the order the saving process armed them in,
 * and QEMU keeps equal-expiry timers in arming order).  They are collected here and armed by s4_timers_flush() in (expiry, saved arming sequence) order. */
typedef struct S4PendingTimer {
    QEMUTimer *t;
    int64_t val;
    uint64_t seq;
} S4PendingTimer;
static GArray *s4_pending_timers;

static gint s4_pending_cmp(gconstpointer a, gconstpointer b)
{
    const S4PendingTimer *x = a, *y = b;

    if (x->val != y->val) {
        return x->val < y->val ? -1 : 1;
    }
    return x->seq < y->seq ? -1 : (x->seq > y->seq ? 1 : 0);
}

static void s4_timers_flush(void)
{
    if (!s4_pending_timers) {
        return;
    }
    g_array_sort(s4_pending_timers, s4_pending_cmp);
    for (guint i = 0; i < s4_pending_timers->len; i++) {
        S4PendingTimer *p = &g_array_index(s4_pending_timers, S4PendingTimer, i);
        timer_mod_ns(p->t, p->val);
    }
    g_array_set_size(s4_pending_timers, 0);
}

void s4_xfer_timer(S4IO *io, QEMUTimer *t)
{
    /* kind 0 = unarmed; 1 = virtual clock, absolute ns; 2 = other clock, remaining ns */
    int64_t kind = 0, val = 0, seq = 0;

    if (!io->load) {
        if (timer_pending(t)) {
            QEMUClockType type = timerlist_get_clock(t->timer_list);
#ifndef S5_NOCOUNT
            seq = t->s4_seq;
#endif
            if (type == QEMU_CLOCK_VIRTUAL) {
                kind = 1;
                val = timer_expire_time_ns(t);
            } else {
                kind = 2 + type;
                val = (int64_t)timer_expire_time_ns(t) - qemu_clock_get_ns(type);
            }
        }
    }
    s4_xfer_i64(io, &kind);
    s4_xfer_i64(io, &val);
    s4_xfer_i64(io, &seq);
    if (io->load) {
        if (kind == 0) {
            timer_del(t);
        } else if (kind == 1) {
            S4PendingTimer p = { t, val, (uint64_t)seq };

            timer_del(t);
            if (!s4_pending_timers) {
                s4_pending_timers = g_array_new(false, false, sizeof(S4PendingTimer));
            }
            g_array_append_val(s4_pending_timers, p);
        } else {
            QEMUClockType type = kind - 2;
            timer_mod_ns(t, qemu_clock_get_ns(type) + val);
        }
    }
}

/* a VMStateDescription-described object (ptimer): length-prefixed vmstate blob */
static void s4_xfer_vmsd(S4IO *io, const VMStateDescription *vmsd, void *opaque)
{
    QIOChannelBuffer *bioc;
    QEMUFile *f;
    uint32_t n = 0;

    if (!io->load) {
        bioc = qio_channel_buffer_new(256);
        f = qemu_file_new_output(QIO_CHANNEL(bioc));
        vmstate_save_state(f, vmsd, opaque, NULL);
        qemu_fflush(f);
        n = bioc->usage;
        s4_xfer(io, &n, sizeof(n));
        s4_xfer(io, bioc->data, n);
        qemu_fclose(f);
        object_unref(OBJECT(bioc));
    } else {
        s4_xfer(io, &n, sizeof(n));
        if (io->err || n > 4096 || io->rpos + n > io->rn) {
            io->err = true;
            return;
        }
        bioc = qio_channel_buffer_new(n ? n : 1);
        qio_channel_write_all(QIO_CHANNEL(bioc), (const char *)io->r + io->rpos, n, &error_abort);
        io->rpos += n;
        qio_channel_io_seek(QIO_CHANNEL(bioc), 0, SEEK_SET, &error_abort);
        f = qemu_file_new_input(QIO_CHANNEL(bioc));
        if (vmstate_load_state(f, vmsd, opaque, vmsd->version_id) < 0) {
            io->err = true;
        }
        qemu_fclose(f);
        object_unref(OBJECT(bioc));
    }
}

void s4_register(const char *name, S4Fn fn, void *opaque)
{
    S4Item *it;

    if (!s4_enabled()) {
        return;
    }
    if (!s4_items) {
        s4_items = g_ptr_array_new();
    }
    it = g_new0(S4Item, 1);
    it->name = g_strdup(name);
    it->fn = fn;
    it->opaque = opaque;
    g_ptr_array_add(s4_items, it);
}

/* ---- table-driven plain objects ---- */
typedef struct S4Tbl {
    uint8_t *base;
    size_t size;
    const S4Range *ranges;
    unsigned nr, nt, np, nh;
    const uint32_t *timers, *ptimers;
    const S4Heap *heap;
} S4Tbl;

static void s4_tbl_xfer(S4IO *io, void *opaque)
{
    S4Tbl *t = opaque;
    unsigned i;

    for (i = 0; i < t->nr; i++) {
        s4_xfer(io, t->base + t->ranges[i].off, t->ranges[i].len);
    }
    for (i = 0; i < t->nh; i++) {
        uint32_t *regs = *(uint32_t **)(t->base + t->heap[i].ptr_off);
        size_t len = (*(unsigned *)(t->base + t->heap[i].len_off)) & ~3u;
        if (regs) {
            s4_xfer(io, regs, len);
        }
    }
    for (i = 0; i < t->nt; i++) {
        QEMUTimer *tm = *(QEMUTimer **)(t->base + t->timers[i]);
        if (tm) {
            s4_xfer_timer(io, tm);
        }
    }
    for (i = 0; i < t->np; i++) {
        ptimer_state *p = *(ptimer_state **)(t->base + t->ptimers[i]);
        if (p) {
            s4_xfer_vmsd(io, &vmstate_ptimer, p);
        }
    }
}

void s4_register_table(const char *name, void *base, size_t size,
                       const S4Range *ranges, unsigned nr, const uint32_t *timers, unsigned nt,
                       const uint32_t *ptimers, unsigned np, const S4Heap *heap, unsigned nh)
{
    S4Tbl *t;

    if (!s4_enabled()) {
        return;
    }
    t = g_new0(S4Tbl, 1);
    t->base = base;
    t->size = size;
    t->ranges = ranges;
    t->nr = nr;
    t->timers = timers;
    t->nt = nt;
    t->ptimers = ptimers;
    t->np = np;
    t->heap = heap;
    t->nh = nh;
    s4_register(name, s4_tbl_xfer, t);
}

/* ---- memory-map state of every MemoryRegion (QOM children), by canonical path ---- */
typedef struct S4MrRec {
    char *path;
    MemoryRegion *mr;
} S4MrRec;

static int s4_mr_collect(Object *obj, void *opaque)
{
    GPtrArray *a = opaque;

    if (object_dynamic_cast(obj, TYPE_MEMORY_REGION)) {
        S4MrRec *r = g_new0(S4MrRec, 1);
        r->path = object_get_canonical_path(obj);
        r->mr = MEMORY_REGION(obj);
        g_ptr_array_add(a, r);
    }
    return 0;
}

static gint s4_mr_cmp(gconstpointer a, gconstpointer b)
{
    return strcmp((*(S4MrRec **)a)->path, (*(S4MrRec **)b)->path);
}

static void s4_xfer_str(S4IO *io, char **s)
{
    uint32_t n = io->load ? 0 : (*s ? strlen(*s) : 0);

    s4_xfer(io, &n, sizeof(n));
    if (io->load) {
        if (io->err || n > 4096 || io->rpos + n > io->rn) {
            io->err = true;
            *s = g_strdup("");
            return;
        }
        *s = g_strndup((const char *)io->r + io->rpos, n);
        io->rpos += n;
    } else if (n) {
        s4_xfer(io, *s, n);
    }
}

static void s4_mr_xfer(S4IO *io, void *opaque)
{
    GPtrArray *a = g_ptr_array_new();
    uint32_t n;
    unsigned i;
    GHashTable *byname = NULL;

    object_child_foreach_recursive(object_get_root(), s4_mr_collect, a);
    g_ptr_array_sort(a, s4_mr_cmp);
    n = a->len;
    s4_xfer(io, &n, sizeof(n));
    if (io->load) {
        byname = g_hash_table_new(g_str_hash, g_str_equal);
        for (i = 0; i < a->len; i++) {
            S4MrRec *r = g_ptr_array_index(a, i);
            g_hash_table_insert(byname, r->path, r);
        }
    } else if (n != a->len) {
        io->err = true;
    }
    memory_region_transaction_begin();
    for (i = 0; i < n && !io->err; i++) {
        char *path = NULL, *cpath = NULL;
        int64_t addr = 0, off = 0, size = 0;
        int32_t prio = 0;
        uint8_t en = 0, has_c = 0;
        S4MrRec *r = NULL;
        MemoryRegion *mr = NULL;

        if (!io->load) {
            r = g_ptr_array_index(a, i);
            mr = r->mr;
            path = r->path;
            has_c = mr->container != NULL;
            if (mr->container) {
                cpath = object_get_canonical_path(OBJECT(mr->container));
            }
            addr = mr->addr;
            prio = mr->priority;
            en = mr->enabled;
            off = mr->alias ? mr->alias_offset : 0;
            size = (int64_t)memory_region_size(mr);
        }
        s4_xfer_str(io, &path);
        s4_xfer(io, &has_c, 1);
        if (has_c) {
            s4_xfer_str(io, &cpath);
        }
        s4_xfer_i64(io, &addr);
        s4_xfer(io, &prio, sizeof(prio));
        s4_xfer(io, &en, 1);
        s4_xfer_i64(io, &off);
        s4_xfer_i64(io, &size);
        if (io->load && !io->err) {
            r = g_hash_table_lookup(byname, path);
            if (!r) {
                error_report("s4: memory region %s not present in this process", path);
                io->err = true;
            } else {
                mr = r->mr;
                MemoryRegion *cont = has_c && cpath ? MEMORY_REGION(object_resolve_path_type(cpath, TYPE_MEMORY_REGION, NULL)) : NULL;
                if (mr->container != cont) {
                    if (mr->container) {
                        memory_region_del_subregion(mr->container, mr);
                    }
                    if (cont) {
                        memory_region_add_subregion_overlap(cont, addr, mr, prio);
                    }
                } else if (cont && (mr->addr != (hwaddr)addr)) {
                    memory_region_set_address(mr, addr);
                }
                if (mr->alias && mr->alias_offset != (hwaddr)off) {
                    memory_region_set_alias_offset(mr, off);
                }
                if (memory_region_size(mr) != (uint64_t)size) {
                    memory_region_set_size(mr, size);
                }
                if (mr->enabled != !!en) {
                    memory_region_set_enabled(mr, en);
                }
            }
        }
        if (io->load) {
            g_free(path);
            g_free(cpath);
        } else {
            g_free(cpath);
        }
    }
    memory_region_transaction_commit();
    for (i = 0; i < a->len; i++) {
        S4MrRec *r = g_ptr_array_index(a, i);
        g_free(r->path);
        g_free(r);
    }
    g_ptr_array_free(a, true);
    if (byname) {
        g_hash_table_destroy(byname);
    }
}

/* ---- ARMv7M DWT shadow state (not in any VMState) ---- */
static int s4_armv7m_collect(Object *obj, void *opaque)
{
    GPtrArray *a = opaque;

    if (object_dynamic_cast(obj, TYPE_ARMV7M)) {
        g_ptr_array_add(a, obj);
    }
    return 0;
}

static void s4_dwt_xfer(S4IO *io, void *opaque)
{
    GPtrArray *a = g_ptr_array_new();
    unsigned i;
    uint32_t n;

    object_child_foreach_recursive(object_get_root(), s4_armv7m_collect, a);
    /* order by path for process independence */
    n = a->len;
    s4_xfer(io, &n, sizeof(n));
    for (i = 0; i < n && !io->err; i++) {
        ARMv7MState *m = ARMV7M(g_ptr_array_index(a, i));
        s4_xfer(io, &m->dwt_ctrl, sizeof(m->dwt_ctrl));
        s4_xfer(io, &m->dwt_cyccnt, sizeof(m->dwt_cyccnt));
    }
    g_ptr_array_free(a, true);
}

/* ---- the section ---- */
static void s4_item_run(S4Item *it, S4IO *io)
{
    it->fn(io, it->opaque);
}

static void s4_save_state(QEMUFile *f, void *opaque)
{
    unsigned i;

    if (getenv("OURS_S4_TRACE")) {
        fprintf(stderr, "s4: save_state virtual_ns=%" PRId64 " icount_enabled=%d\n", qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), icount_enabled());
    }
    qemu_put_be32(f, S4_MAGIC);
    qemu_put_be32(f, s4_items->len);
    for (i = 0; i < s4_items->len; i++) {
        S4Item *it = g_ptr_array_index(s4_items, i);
        S4IO io = { .load = false, .w = g_byte_array_new() };

        s4_item_run(it, &io);
        qemu_put_be32(f, strlen(it->name));
        qemu_put_buffer(f, (const uint8_t *)it->name, strlen(it->name));
        qemu_put_be64(f, io.w->len);
        qemu_put_buffer(f, io.w->data, io.w->len);
        g_byte_array_free(io.w, true);
    }
}

static int s4_load_state(QEMUFile *f, void *opaque, int version_id)
{
    uint32_t magic = qemu_get_be32(f), n = qemu_get_be32(f), i;

    if (getenv("OURS_S4_TRACE")) {
        fprintf(stderr, "s4: load_state begin virtual_ns=%" PRId64 "\n", qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    }

    if (magic != S4_MAGIC || n != s4_items->len) {
        error_report("s4: bad section header (magic 0x%x, %u items, expected %u)", magic, n, s4_items->len);
        return -EINVAL;
    }
    for (i = 0; i < n; i++) {
        S4Item *it = g_ptr_array_index(s4_items, i);
        uint32_t nl = qemu_get_be32(f);
        char name[128] = "";
        uint64_t len;
        uint8_t *buf;
        S4IO io = { .load = true };

        if (nl >= sizeof(name)) {
            return -EINVAL;
        }
        qemu_get_buffer(f, (uint8_t *)name, nl);
        if (strcmp(name, it->name) != 0) {
            error_report("s4: item %u is '%s' in the stream but '%s' in this process", i, name, it->name);
            return -EINVAL;
        }
        len = qemu_get_be64(f);
        buf = g_malloc(len ? len : 1);
        qemu_get_buffer(f, buf, len);
        io.r = buf;
        io.rn = len;
        s4_item_run(it, &io);
        if (io.err || io.rpos != io.rn) {
            error_report("s4: item '%s' consumed %zu of %zu bytes%s", name, io.rpos, io.rn, io.err ? " (error)" : "");
            g_free(buf);
            return -EINVAL;
        }
        g_free(buf);
    }
    s4_timers_flush();
    if (getenv("OURS_S4_TRACE")) {
        fprintf(stderr, "s4: load_state end virtual_ns=%" PRId64 "\n", qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    }
    return 0;
}

static const SaveVMHandlers s4_handlers = {
    .save_state = s4_save_state,
    .load_state = s4_load_state,
};

/* ---- digests (debug aid: compare a full boot with a loaded run at the same virtual time) ---- */
static const char *s4_dump_tag = "x";

static int s4_ram_digest_cb(RAMBlock *rb, void *opaque)
{
    uint8_t *host = qemu_ram_get_host_addr(rb);
    ram_addr_t len = qemu_ram_get_used_length(rb);
    GChecksum *ck = g_checksum_new(G_CHECKSUM_SHA256);
    uint64_t nz = 0;

    for (ram_addr_t o = 0; o < len; o += 4096) {
        size_t n = MIN(4096, len - o);
        if (!buffer_is_zero(host + o, n)) {
            uint64_t idx = o;
            g_checksum_update(ck, (const guchar *)&idx, sizeof(idx));
            g_checksum_update(ck, host + o, n);
            nz++;
        }
    }
    fprintf(stderr, "s4dg: ram %s nonzero_pages=%" PRIu64 " sha=%.16s\n", qemu_ram_get_idstr(rb), nz, g_checksum_get_string(ck));
    if (getenv("OURS_S4_DUMP_DIR") && nz) {
        char *fn = g_strdup_printf("%s/%s.ram.%s.bin", getenv("OURS_S4_DUMP_DIR"), s4_dump_tag, qemu_ram_get_idstr(rb));
        FILE *f = fopen(fn, "wb");
        for (ram_addr_t o = 0; f && o < len; o += 4096) {
            size_t n = MIN(4096, len - o);
            if (!buffer_is_zero(host + o, n)) {
                uint64_t idx = o;
                fwrite(&idx, sizeof(idx), 1, f);
                fwrite(host + o, 1, n, f);
            }
        }
        if (f) {
            fclose(f);
        }
        g_free(fn);
    }
    g_checksum_free(ck);
    return 0;
}

static void s4_digest(const char *tag)
{
    unsigned i;
    GChecksum *all = g_checksum_new(G_CHECKSUM_SHA256);

    s4_dump_tag = tag;
    fprintf(stderr, "s4dg: %s virtual_ns=%" PRId64 "\n", tag, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    for (i = 0; i < s4_items->len; i++) {
        S4Item *it = g_ptr_array_index(s4_items, i);
        S4IO io = { .load = false, .w = g_byte_array_new() };
        GChecksum *ck = g_checksum_new(G_CHECKSUM_SHA256);

        s4_item_run(it, &io);
        g_checksum_update(ck, io.w->data, io.w->len);
        g_checksum_update(all, io.w->data, io.w->len);
        fprintf(stderr, "s4dg: %s item %s len=%u sha=%.16s\n", tag, it->name, io.w->len, g_checksum_get_string(ck));
        if (getenv("OURS_S4_DUMP_DIR")) {
            char *fn = g_strdup_printf("%s/%s.%s.bin", getenv("OURS_S4_DUMP_DIR"), tag, it->name);
            for (char *c = fn + strlen(getenv("OURS_S4_DUMP_DIR")) + 1; *c; c++) {
                if (*c == '/') {
                    *c = '_';
                }
            }
            g_file_set_contents(fn, (const char *)io.w->data, io.w->len, NULL);
            g_free(fn);
        }
        g_checksum_free(ck);
        g_byte_array_free(io.w, true);
    }
    fprintf(stderr, "s4dg: %s items-all sha=%.16s\n", tag, g_checksum_get_string(all));
    g_checksum_free(all);
    qemu_ram_foreach_block(s4_ram_digest_cb, NULL);
}

/* ---- virtual-time control ---- */
typedef struct S4Ctl {
    int kind; /* 0 stop, 1 quit, 2 digest, 3 save */
    QEMUTimer *timer;
    int64_t ms;   /* the requested time in ms (rounded down, for messages) */
    int64_t ns;   /* the exact virtual time; the switches accept fractional ms, e.g. 29000.000123 */
    char *path;
} S4Ctl;

static void s4_ctl_fire(void *opaque)
{
    S4Ctl *c = opaque;
    int64_t now_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    char tag[64];

    snprintf(tag, sizeof(tag), "t=%" PRId64 "ms", c->ms);   /* digest tag: whole ms */
    if (c->kind == 0) {
        fprintf(stderr, "s4: stop at virtual %" PRId64 " ns (target %" PRId64 " ms)\n", now_ns, c->ms);
        vm_stop(RUN_STATE_PAUSED);
    } else if (c->kind == 3) {
        fprintf(stderr, "s4: save timer fired at virtual %" PRId64 " ns (target %" PRId64 " ms)\n", now_ns, c->ms);
        qemu_log("s4: marker save-point\n");
        if (c->path) {
            s4_do_save(c->path);
        }
    } else if (c->kind == 1) {
        fprintf(stderr, "s4: quit at virtual %" PRId64 " ns (target %" PRId64 " ms)\n", now_ns, c->ms);
        qemu_system_shutdown_request(SHUTDOWN_CAUSE_HOST_QMP_QUIT);
    } else {
        vm_stop(RUN_STATE_PAUSED);
        s4_digest(tag);
        vm_start();
    }
}

static void s4_ctl_install(const char *env, int kind)
{
    const char *e = getenv(env);
    char *dup, *tok, *save;

    if (!e || !*e) {
        return;
    }
    dup = g_strdup(e);
    for (tok = strtok_r(dup, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        S4Ctl *c = g_new0(S4Ctl, 1);
        c->kind = kind;
        c->ns = (int64_t)llround(strtod(tok, NULL) * 1e6);
        c->ms = c->ns / 1000000;
        c->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, s4_ctl_fire, c);
        timer_mod_ns(c->timer, c->ns);
    }
    g_free(dup);
}

#include "s4_tables.inc"

void ours_lenient_s4_register(void);
void ours_pch_s4_xfer(S4IO *io, void *opaque);
void bes_rtc_s4_xfer(S4IO *io, void *opaque);
void ours_hb_s4_xfer(S4IO *io, void *opaque);
extern int s4_rr_cpu_next, s4_rr_start_cpu;
extern int64_t s4_rr_kick_load_ns;
int64_t s4_rr_kick_expire_ns(void);

static void s4_rr_xfer(S4IO *io, void *opaque)
{
    int64_t next = s4_rr_cpu_next, kick = s4_rr_kick_expire_ns();

    s4_xfer_i64(io, &next);
    s4_xfer_i64(io, &kick);
    if (io->load) {
        s4_rr_start_cpu = next;
        s4_rr_kick_load_ns = kick;
    }
}

/* ---- S5: key, guard, snapshot files ---------------------------------------------------------------------------------------------
 * The pure logic (sha256, key set, header, builder, comparer, parser) is hw/arm/s4_guard.h, libc only, so a host test can compile it.
 * This part gathers the facts that go into the key (command line, environment, image digests, RAM digest, build facts), writes the
 * pair of files (.dev = header + QEMU device-state stream, .ram = non-zero 4 KB pages) and loads them back.
 *
 * Files:  <prefix>.<key16>.dev and <prefix>.<key16>.ram   (key16 = first 16 hex digits of the key hash: one snapshot per key)
 * OURS_S4_LOAD=<prefix> derives the file name from this process's own key; OURS_S4_LOAD=<path ending .dev> names a file explicitly (the
 * guard then compares the keys inside it with this process's keys and names every difference).
 * OURS_S4_FORCE=1 allows a save to replace an existing snapshot of the same key whose save point differs (or whose header is unreadable).
 */
extern int ours_s4_argc;
extern char **ours_s4_argv;
extern char **environ;

static GHashTable *s4_noted;                 /* role -> "<sha256 hex> <bytes>" from the load-site hooks */
static S4Key s4_key;
static char s4_key_hex[65];
static bool s4_key_ready, s4_key_unsupported;
static char *s4_load_path;
static char *s4_save_prefix;                 /* OURS_S4_SAVE_AT=<ms>:<prefix>, NULL for "none" or no path */
static int64_t s4_save_at_ns = -1;
static S4FaultCheck s4_fault_cb;
static void *s4_fault_opaque;

static void s4_noted_add(const char *role, char *val)
{
    char *old;

    if (!s4_noted) {
        s4_noted = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    }
    old = g_hash_table_lookup(s4_noted, role);
    if (old && strcmp(old, val) != 0) {
        error_report("s4: input '%s' was loaded twice with different bytes (%s and %s)", role, old, val);
        exit(1);
    }
    g_hash_table_insert(s4_noted, g_strdup(role), val);
}

void s4_note_image(const char *role, const void *data, size_t len)
{
    char hex[65];

    if (!s4_enabled()) {
        return;
    }
    s4g_sha_hex(data, len, hex);
    s4_noted_add(role, g_strdup_printf("%s %zu", hex, len));
}

void s4_note_file(const char *role, const char *path)
{
    gchar *data = NULL;
    gsize len = 0;

    if (!s4_enabled() || !path || !*path) {
        return;
    }
    if (g_file_get_contents(path, &data, &len, NULL)) {
        s4_note_image(role, data, len);
        g_free(data);
    }   /* an unreadable file: the real loader reports it */
}

static const char *s4_icount_mode(void)
{
    static char buf[256];
    const char *opt = "none";

    for (int i = 1; i + 1 < ours_s4_argc; i++) {
        if (!strcmp(ours_s4_argv[i], "-icount")) {
            opt = ours_s4_argv[i + 1];
        }
    }
    snprintf(buf, sizeof(buf), "enabled=%d opts=%s", (int)icount_enabled(), opt);
    return buf;
}

static int s4_ram_init_cb(RAMBlock *rb, void *opaque)
{
    GPtrArray *a = opaque;     /* pairs: name, value */
    uint8_t *host = qemu_ram_get_host_addr(rb);
    ram_addr_t len = qemu_ram_get_used_length(rb);
    S4Sha sha;
    uint8_t d[32];
    char hex[65], *nm = g_strdup(qemu_ram_get_idstr(rb));
    uint64_t nz = 0;

    s4g_sha_init(&sha);
    for (ram_addr_t o = 0; o < len; o += 4096) {
        size_t n = MIN(4096, len - o);
        if (!buffer_is_zero(host + o, n)) {
            uint64_t idx = o;
            s4g_sha_update(&sha, &idx, sizeof(idx));
            s4g_sha_update(&sha, host + o, n);
            nz++;
        }
    }
    s4g_sha_final(&sha, d);
    s4g_hex(d, 32, hex);
    for (char *c = nm; *c; c++) {
        if ((unsigned char)*c < 0x21 || (unsigned char)*c > 0x7e || *c == '=') {
            *c = '_';
        }
    }
    for (unsigned dup = 1; ; dup++) {
        bool seen = false;
        for (guint i = 0; i < a->len; i += 2) {
            seen |= !strcmp(g_ptr_array_index(a, i), nm);
        }
        if (!seen) {
            break;
        }
        char *n2 = g_strdup_printf("%s.%u", nm, dup);
        g_free(nm);
        nm = n2;
    }
    g_ptr_array_add(a, nm);
    g_ptr_array_add(a, g_strdup_printf("%" PRIu64 " %s", nz, hex));
    return 0;
}

static void s4_fatal_key(const char *what, const char *detail)
{
    error_report("s4: cannot build the snapshot key: %s: %s", what, detail);
    exit(1);
}

/* the code identity of this executable (hw/arm/s4_codeid.h says what the value is and what it does not cover).  Called only from
 * s4_finalize_key, which only runs with OURS_S4 set.  The value is hashed from the executable's FILE; the file's __TEXT,__text is checked
 * against the running image's before it is trusted, so that an executable replaced on disk after start-up (a rebuild while this process
 * runs) is refused instead of naming code that is not the code running. */
static bool s4_code_id(char id[65], char *err, size_t en)
{
#ifdef __APPLE__
    char path[PATH_MAX], text[65], mem[65];
    uint32_t pn = sizeof(path);
    unsigned long msz = 0;
    const uint8_t *mt;

    if (_NSGetExecutablePath(path, &pn) != 0) {
        snprintf(err, en, "cannot get the executable path");
        return false;
    }
    if (!s4c_file_id(path, id, text, err, en)) {
        return false;
    }
    mt = (const uint8_t *)getsectiondata(_NSGetMachExecuteHeader(), "__TEXT", "__text", &msz);
    if (!mt) {
        snprintf(err, en, "cannot find __TEXT,__text of the running image");
        return false;
    }
    s4g_sha_hex(mt, msz, mem);
    if (strcmp(mem, text) != 0) {
        snprintf(err, en, "the executable file on disk is not the running image (its __TEXT,__text differs); it was replaced after start-up");
        return false;
    }
    return true;
#else
    snprintf(err, en, "no code identity is implemented for this host");
    return false;
#endif
}

/* Build this process's key at the first vm_start: the images are in memory (rom_reset has run), the guest has not executed an instruction. */
static void s4_finalize_key(bool want)
{
    S4Ctx c = { 0 };
    S4Inputs in = { 0 };
    const char *refuse = NULL;
    char err[512] = "";
    GPtrArray *img = g_ptr_array_new(), *ram = g_ptr_array_new();
    S4Digest *imgd, *ramd;
    S4SizeRecG *sz = g_new0(S4SizeRecG, G_N_ELEMENTS(s4_sizeof_list));
    GHashTableIter hi;
    gpointer hk, hv;
    guint i;

    if (!ours_s4_argv) {
        if (want) {
            s4_fatal_key("the command line was not recorded", "system/vl.c hook missing");
        }
        s4_key_unsupported = true;
        return;
    }
    for (i = 0; i < G_N_ELEMENTS(s4_sizeof_list); i++) {
        sz[i].name = s4_sizeof_list[i].name;
        sz[i].size = s4_sizeof_list[i].size;
    }
    c.qemu_version = QEMU_VERSION;
    c.icount_mode = s4_icount_mode();
    c.s3_notify = ours_s3_switch_on("OURS_S3_NO_ICOUNT_NOTIFY");
    c.s3_jit = ours_s3_switch_on("OURS_S3_JIT_ELIDE");
    c.s3_envcache = ours_s3_switch_on("OURS_S3_ENVCACHE");
    c.table_sha256 = S4_TABLE_INPUT_SHA256;
    c.sizes = sz;
    c.nsizes = G_N_ELEMENTS(s4_sizeof_list);
    c.argc = ours_s4_argc;
    c.argv = ours_s4_argv;
    c.envp = environ;
    if (!s4g_collect_inputs(&c, &in, &refuse, err, sizeof(err))) {
        if (want) {
            s4_fatal_key("command line or environment", err);
        }
        s4_key_unsupported = true;
        return;
    }
    if (refuse) {
        if (want) {
            error_report("s4: refusing: '%s' is not supported with a snapshot (its contents are not enumerated)", refuse);
            exit(1);
        }
        s4_key_unsupported = true;
        return;
    }
    /* images: the file at its path (read now), checked against the bytes the load-site hook saw */
    for (size_t k = 0; k < in.n; k++) {
        gchar *data = NULL;
        gsize len = 0;
        char hex[65];
        char *val;
        const char *noted = s4_noted ? g_hash_table_lookup(s4_noted, in.v[k].role) : NULL;

        if (in.v[k].hook_only) {
            if (!noted) {
                s4_fatal_key(in.v[k].role, "standard input was named but no load-site hook hashed it");
            }
            val = g_strdup(noted);
        } else {
            if (!g_file_get_contents(in.v[k].path, &data, &len, NULL)) {
                if (want) {
                    s4_fatal_key(in.v[k].role, "cannot read the input file");
                }
                s4_key_unsupported = true;
                return;
            }
            s4g_sha_hex(data, len, hex);
            g_free(data);
            val = g_strdup_printf("%s %zu", hex, (size_t)len);
            if (noted && strcmp(noted, val) != 0) {
                error_report("s4: input '%s' changed between the load at start-up (%s) and now (%s)", in.v[k].role, noted, val);
                exit(1);
            }
        }
        g_ptr_array_add(img, g_strdup(in.v[k].role));
        g_ptr_array_add(img, val);
    }
    if (s4_noted) {
        g_hash_table_iter_init(&hi, s4_noted);
        while (g_hash_table_iter_next(&hi, &hk, &hv)) {
            bool have = false;

            for (guint j = 0; j < img->len; j += 2) {
                have |= !strcmp(g_ptr_array_index(img, j), (const char *)hk);
            }
            if (!have) {
                g_ptr_array_add(img, g_strdup(hk));
                g_ptr_array_add(img, g_strdup(hv));
            }
        }
    }
    qemu_ram_foreach_block(s4_ram_init_cb, ram);
    imgd = g_new0(S4Digest, img->len / 2 + 1);
    for (i = 0; i < img->len / 2; i++) {
        imgd[i].name = g_ptr_array_index(img, 2 * i);
        imgd[i].value = g_ptr_array_index(img, 2 * i + 1);
    }
    ramd = g_new0(S4Digest, ram->len / 2 + 1);
    for (i = 0; i < ram->len / 2; i++) {
        ramd[i].name = g_ptr_array_index(ram, 2 * i);
        ramd[i].value = g_ptr_array_index(ram, 2 * i + 1);
    }
    c.imgs = imgd;
    c.nimgs = img->len / 2;
    c.ram = ramd;
    c.nram = ram->len / 2;
    if (!s4g_build_key(&c, &s4_key, err, sizeof(err))) {
        s4_fatal_key("key set", err);
    }
    {   /* the emulator code identity, key name code.id (the key set is re-sorted: the header builder requires name order) */
        char code[65];
        char e2[512] = "";

        if (!s4_code_id(code, e2, sizeof(e2)) || !s4k_add(&s4_key, "code.id", code, e2, sizeof(e2))) {
            if (want) {
                s4_fatal_key("code identity", e2);
            }
            s4k_free(&s4_key);
            s4_key_unsupported = true;
            return;
        }
        s4k_sort(&s4_key);
    }
    {   /* the input socket's tick carrier (key pair input.tick = the tick in ms), only when it is armed: a run without it has the key set of
         * the base build, byte for byte. A snapshot saved with a tick loads only with the same tick; the comparer names input.tick otherwise. */
        const char *tk = ours_input_tick_key();
        char e3[128] = "";

        if (tk) {
            if (!s4k_add(&s4_key, "input.tick", tk, e3, sizeof(e3))) {
                s4_fatal_key("input tick", e3);
            }
            s4k_sort(&s4_key);
        }
    }
    s4k_hash_hex(&s4_key, s4_key_hex);
    s4_key_ready = true;
    s4i_free(&in);
}

static char *s4_snap_path(const char *prefix, const char *ext)
{
    return g_strdup_printf("%s.%.16s.%s", prefix, s4_key_hex, ext);
}

bool ours_codec_in_use(void);   /* ours_codec_mic.h, in best1700.c */

static const char *const u0_env[] = { "OURS_UART0_CONSOLE", "OURS_UART0_SCRIPT", "OURS_UART0_LOG", NULL };   /* H75 */

static void s4_fault_or_die(const char *when)
{
    const char *why = s4_fault_cb ? s4_fault_cb(s4_fault_opaque) : NULL;

    if (ours_cov_on) {   /* the coverage logger's seen flags and counters are not in the snapshot: a continuation would log only what runs after the load point */
        error_report("s4: refusing to %s a snapshot: the coverage logger is on (OURS_COV and OURS_COV_OUT are set); its state is not part of the snapshot, so a continuation would report only the code that runs after the load point; unset OURS_COV for a snapshot run", when);
        exit(1);
    }
    if (getenv("OURS_PMIC77713")) {   /* H74: the MAX77713 stand-in's register file is not in the snapshot tables: a load would restart it from zero while the guest believes its init ran */
        error_report("s4: refusing to %s a snapshot: the MAX77713 stand-in is on (OURS_PMIC77713 is set); its register file is not part of the snapshot; unset OURS_PMIC77713 for a snapshot run", when);
        exit(1);
    }
    if (getenv("OURS_CHIP_RESET") && *getenv("OURS_CHIP_RESET")) {   /* H86, H87: the chip-reset trap's pending flag, request count and kept words are not in the snapshot tables */
        error_report("s4: refusing to %s a snapshot: the chip-reset trap is on (OURS_CHIP_RESET is set); its state is not part of the snapshot; unset OURS_CHIP_RESET for a snapshot run", when);
        exit(1);
    }
    if (getenv("OURS_FLASH_REMAP") && *getenv("OURS_FLASH_REMAP")) {   /* H89: the remap windows are file-scope memory regions, not in the snapshot tables */
        error_report("s4: refusing to %s a snapshot: the flash remap model is on (OURS_FLASH_REMAP is set); its state is not part of the snapshot; unset OURS_FLASH_REMAP for a snapshot run", when);
        exit(1);
    }
    if (getenv("OURS_DMA2") && *getenv("OURS_DMA2")) {   /* H88: the third DMA instance's registers are file-scope, not in the snapshot tables */
        error_report("s4: refusing to %s a snapshot: the DMA2 model is on (OURS_DMA2 is set); its state is not part of the snapshot; unset OURS_DMA2 for a snapshot run", when);
        exit(1);
    }
    if (ours_codec_in_use()) {   /* H100: the audio chip's registers and sample clock are file-scope, not in the snapshot tables */
        error_report("s4: refusing to %s a snapshot: the microphone's chip has been used in this run (hw/arm/ours_codec_mic.h); its state is not part of the snapshot", when);
        exit(1);
    }
    for (const char *const *n = u0_env; *n; n++) {
        const char *v = getenv(*n);

        if (v && *v) {   /* H75: the AP UART0 console harness (tick timer, script position, staged host bytes, transcript log) is not in the snapshot: a load would restart the script and the log while the guest console state is the loaded one */
            error_report("s4: refusing to %s a snapshot: the AP UART0 console harness is on (%s is set); its state is not part of the snapshot; unset OURS_UART0_CONSOLE, OURS_UART0_SCRIPT and OURS_UART0_LOG for a snapshot run", when, *n);
            exit(1);
        }
    }
    if (why) {
        error_report("s4: refusing to %s a snapshot: %s (fault-injection state is not part of the validated snapshot)", when, why);
        exit(1);
    }
}

static const char *s4_hooks_text(void)
{
    static char buf[512];
    const char *n[] = { "OURS_S4_STOP_AT", "OURS_S4_QUIT_AT", "OURS_S4_DIGEST_AT" };
    size_t used = 0;

    buf[0] = 0;
    for (int i = 0; i < 3; i++) {
        const char *v = getenv(n[i]);
        used += snprintf(buf + used, sizeof(buf) - used, "%s%s=%s", i ? ";" : "", n[i], v ? v : "");
        if (used >= sizeof(buf)) {
            break;
        }
    }
    return buf;
}

static bool s4_force(void)
{
    const char *f = getenv("OURS_S4_FORCE");

    return f && *f && strcmp(f, "0") != 0;
}

/* A save must not replace a snapshot of the same key that has another save point (one snapshot per image set), nor one whose header
 * cannot be read, unless OURS_S4_FORCE=1. */
static void s4_save_check_existing(const char *devpath)
{
    gchar *data = NULL;
    gsize len = 0;
    S4Key old;
    size_t hl = 0;
    char err[256] = "", msg[2048], *bn;
    const char *sv;

    if (!g_file_test(devpath, G_FILE_TEST_EXISTS)) {
        return;
    }
    bn = g_path_get_basename(devpath);
    if (!g_file_get_contents(devpath, &data, &len, NULL)) {
        snprintf(err, sizeof(err), "cannot read it");
    } else if (s4h_parse((const uint8_t *)data, len, &old, &hl, err, sizeof(err))) {
        sv = s4k_get(&old, "meta.save_at_ns");
        if (s4k_compare(&old, &s4_key, msg, sizeof(msg)) == 0 && sv && strtoll(sv, NULL, 10) == s4_save_at_ns) {
            s4k_free(&old);
            g_free(data);
            g_free(bn);
            return;      /* the same key and the same save point: replacing it is the same snapshot again */
        }
        snprintf(err, sizeof(err), "it has save point %s ns (this run: %" PRId64 " ns)%s", sv ? sv : "?", s4_save_at_ns,
                 s4k_compare(&old, &s4_key, msg, sizeof(msg)) ? " and another key" : "");
        s4k_free(&old);
    }
    g_free(data);
    if (s4_force()) {
        fprintf(stderr, "s4: note: OURS_S4_FORCE=1, the existing snapshot %s (%s) will be replaced\n", bn, err);
        g_free(bn);
        return;
    }
    error_report("s4: refusing to overwrite the existing snapshot %s: %s; remove it or set OURS_S4_FORCE=1", bn, err);
    g_free(bn);
    exit(1);
}

/* ---- RAM: non-zero pages of every RAM block, as one buffer ---- */
#define S5_RAM_MAGIC 0x4d523553u   /* "S5RM" */

static int s4_ram_count_cb(RAMBlock *rb, void *opaque)
{
    (*(unsigned *)opaque)++;
    return 0;
}

static void s4_put64(GByteArray *a, uint64_t v)
{
    g_byte_array_append(a, (const uint8_t *)&v, 8);
}

static int s4_ram_pack_cb(RAMBlock *rb, void *opaque)
{
    GByteArray *a = opaque;
    uint8_t *host = qemu_ram_get_host_addr(rb);
    uint64_t len = qemu_ram_get_used_length(rb), nz = 0, nameLen = strlen(qemu_ram_get_idstr(rb));
    size_t nzpos;

    s4_put64(a, nameLen);
    g_byte_array_append(a, (const uint8_t *)qemu_ram_get_idstr(rb), nameLen);
    s4_put64(a, len);
    nzpos = a->len;
    s4_put64(a, 0);
    for (uint64_t o = 0; o < len; o += 4096) {
        size_t n = MIN(4096, len - o);
        if (!buffer_is_zero(host + o, n)) {
            s4_put64(a, o);
            g_byte_array_append(a, host + o, n);
            nz++;
        }
    }
    memcpy(a->data + nzpos, &nz, 8);
    return 0;
}

typedef struct S4RamBlk {
    const char *name;
    uint8_t *host;
    uint64_t len;
} S4RamBlk;

static int s4_ram_collect_cb(RAMBlock *rb, void *opaque)
{
    S4RamBlk b = { qemu_ram_get_idstr(rb), qemu_ram_get_host_addr(rb), qemu_ram_get_used_length(rb) };

    g_array_append_val((GArray *)opaque, b);
    return 0;
}

static uint64_t s4_rd64(const uint8_t *p)
{
    uint64_t v;

    memcpy(&v, p, 8);
    return v;
}

/* Walk the RAM file against this process's RAM blocks without touching anything; with apply set, write the pages (and zero the others). */
static bool s4_ram_walk(const uint8_t *b, size_t n, const uint8_t keyhash[32], GArray *blocks, bool apply, char *err, size_t en)
{
    size_t pos = 8 + 32;
    uint32_t magic, nb;

    if (n < pos) {
        snprintf(err, en, "RAM file is shorter than its header");
        return false;
    }
    memcpy(&magic, b, 4);
    memcpy(&nb, b + 4, 4);
    if (magic != S5_RAM_MAGIC || nb != blocks->len) {
        snprintf(err, en, "RAM file header: magic 0x%x, %u blocks (this process has %u)", magic, nb, blocks->len);
        return false;
    }
    if (memcmp(b + 8, keyhash, 32) != 0) {
        snprintf(err, en, "RAM file belongs to another key (its key digest differs from the .dev header)");
        return false;
    }
    for (guint i = 0; i < blocks->len; i++) {
        S4RamBlk *bk = &g_array_index(blocks, S4RamBlk, i);
        uint64_t nl, len, nz, prev = 0;
        bool first = true;
        uint8_t *seen = NULL;

        if (n - pos < 8 || (nl = s4_rd64(b + pos)) > 255 || n - pos - 8 < nl + 16 || nl != strlen(bk->name) || memcmp(b + pos + 8, bk->name, nl)) {
            snprintf(err, en, "RAM block %u: name mismatch or truncated (this process: '%s')", i, bk->name);
            return false;
        }
        pos += 8 + nl;
        len = s4_rd64(b + pos);
        nz = s4_rd64(b + pos + 8);
        pos += 16;
        if (len != bk->len || nz > len / 4096 + 1) {
            snprintf(err, en, "RAM block '%s': size %" PRIu64 " in the file, %" PRIu64 " here, or a bad page count", bk->name, len, bk->len);
            return false;
        }
        if (apply) {
            seen = g_malloc0(len / 4096 + 1);
        }
        for (uint64_t p = 0; p < nz; p++) {
            uint64_t o;
            size_t pn;

            if (n - pos < 8) {
                snprintf(err, en, "RAM block '%s': truncated", bk->name);
                g_free(seen);
                return false;
            }
            o = s4_rd64(b + pos);
            pos += 8;
            pn = MIN(4096, len - MIN(o, len));
            if (o >= len || (o & 4095) || (!first && o <= prev) || n - pos < pn) {
                snprintf(err, en, "RAM block '%s': bad page offset 0x%" PRIx64 " or truncated", bk->name, o);
                g_free(seen);
                return false;
            }
            if (apply) {
                memcpy(bk->host + o, b + pos, pn);
                seen[o / 4096] = 1;
            }
            pos += pn;
            prev = o;
            first = false;
        }
        if (apply) {
            for (uint64_t o = 0; o < len; o += 4096) {
                size_t pn = MIN(4096, len - o);
                if (!seen[o / 4096] && !buffer_is_zero(bk->host + o, pn)) {
                    memset(bk->host + o, 0, pn);
                }
            }
            g_free(seen);
        }
    }
    if (pos != n) {
        snprintf(err, en, "RAM file has %zu stray bytes at the end", n - pos);
        return false;
    }
    return true;
}

static void s4_put_meta(S4Key *k, const char *name, const char *fmt, ...) G_GNUC_PRINTF(3, 4);
static void s4_put_meta(S4Key *k, const char *name, const char *fmt, ...)
{
    va_list ap;
    char *v;
    char err[256];

    va_start(ap, fmt);
    v = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    if (!s4k_add(k, name, v, err, sizeof(err))) {
        error_report("s4: header: %s", err);
        exit(1);
    }
    g_free(v);
}

static void s4_do_save(const char *prefix)
{
    char *dev = s4_snap_path(prefix, "dev"), *ram = s4_snap_path(prefix, "ram"), *bn;
    GError *gerr = NULL;
    int64_t t0 = qemu_clock_get_ms(QEMU_CLOCK_REALTIME), vns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    QIOChannelBuffer *bioc;
    QEMUFile *f;
    GByteArray *ra, *out;
    unsigned nblocks = 0;
    int rc;
    S4Key hk;
    uint8_t keyh[32], *hdr = NULL;
    size_t hdrlen = 0, plen;
    char hexd[65], hexr[65], e2[256];
    uint8_t *payload;

    s4_fault_or_die("save");
    if (!s4_key_ready) {
        error_report("s4: save: the snapshot key is not ready");
        exit(1);
    }
    s4_save_check_existing(dev);
    /* device state, in memory */
    bioc = qio_channel_buffer_new(8 << 20);
    f = qemu_file_new_output(QIO_CHANNEL(bioc));
    global_state_store();   /* the 'globalstate' section's runstate name is otherwise empty (and unparsable on load) */
    rc = qemu_save_device_state(f);
    qemu_fflush(f);
    plen = bioc->usage;
    payload = g_memdup2(bioc->data, plen ? plen : 1);
    qemu_fclose(f);
    object_unref(OBJECT(bioc));
    /* RAM, in memory */
    qemu_ram_foreach_block(s4_ram_count_cb, &nblocks);
    s4k_hash(&s4_key, keyh);
    ra = g_byte_array_new();
    {
        uint32_t h2[2] = { S5_RAM_MAGIC, nblocks };
        g_byte_array_append(ra, (const uint8_t *)h2, 8);
        g_byte_array_append(ra, keyh, 32);
    }
    qemu_ram_foreach_block(s4_ram_pack_cb, ra);
    s4g_sha_hex(payload, plen, hexd);
    s4g_sha_hex(ra->data, ra->len, hexr);
    /* header: the key plus the meta pairs of this save */
    s4k_init(&hk);
    for (size_t i = 0; i < s4_key.n; i++) {
        if (!s4k_add(&hk, s4_key.kv[i].name, s4_key.kv[i].value, e2, sizeof(e2))) {
            error_report("s4: header: %s", e2);
            exit(1);
        }
    }
    s4_put_meta(&hk, "meta.format", "%s", S4G_FORMAT);
    s4_put_meta(&hk, "meta.key", "%s", s4_key_hex);
    s4_put_meta(&hk, "meta.save_at_ns", "%" PRId64, s4_save_at_ns);
    s4_put_meta(&hk, "meta.save_virtual_ns", "%" PRId64, vns);
    s4_put_meta(&hk, "meta.items", "%u", s4_items->len);
    s4_put_meta(&hk, "meta.dev_bytes", "%zu", plen);
    s4_put_meta(&hk, "meta.dev_sha256", "%s", hexd);
    s4_put_meta(&hk, "meta.ram_bytes", "%u", ra->len);
    s4_put_meta(&hk, "meta.ram_sha256", "%s", hexr);
    s4_put_meta(&hk, "meta.hooks", "%s", s4_hooks_text());
    s4k_sort(&hk);
    if (!s4h_build(&hk, &hdr, &hdrlen, e2, sizeof(e2))) {
        error_report("s4: header: %s", e2);
        exit(1);
    }
    s4k_free(&hk);
    out = g_byte_array_new();
    g_byte_array_append(out, hdr, hdrlen);
    g_byte_array_append(out, payload, plen);
    free(hdr);
    /* both files are written to a temporary name and renamed (g_file_set_contents); the .dev goes last, and it names the .ram by digest */
    if (!g_file_set_contents(ram, (const gchar *)ra->data, ra->len, &gerr) ||
        !g_file_set_contents(dev, (const gchar *)out->data, out->len, &gerr)) {
        error_report("s4: cannot write the snapshot files: %s", gerr ? gerr->message : "?");
        exit(1);
    }
    bn = g_path_get_basename(dev);
    fprintf(stderr, "s4: snapshot saved at virtual %" PRId64 " ns (rc=%d, %u RAM blocks, host %" PRId64 " ms)\n",
            vns, rc, nblocks, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) - t0);
    fprintf(stderr, "s4: mode=snapshot-save key=%.16s save_at=%" PRId64 " ns saved_at=%" PRId64 " ns dev=%zu ram=%u guard=ok file=%s\n",
            s4_key_hex, s4_save_at_ns, vns, plen, ra->len, bn);
    g_free(bn);
    g_byte_array_free(ra, true);
    g_byte_array_free(out, true);
    g_free(payload);
    g_free(dev);
    g_free(ram);
}

static void s4_list_siblings(const char *prefix)
{
    char *dir = g_path_get_dirname(prefix), *base = g_path_get_basename(prefix), *pre = g_strdup_printf("%s.", base);
    GDir *d = g_dir_open(dir, 0, NULL);
    const char *e;
    unsigned n = 0;

    while (d && (e = g_dir_read_name(d))) {
        if (g_str_has_prefix(e, pre) && g_str_has_suffix(e, ".dev")) {
            fprintf(stderr, "s4:   existing snapshot with this prefix: %s\n", e);
            n++;
        }
    }
    if (!n) {
        fprintf(stderr, "s4:   no snapshot file with this prefix exists\n");
    }
    if (d) {
        g_dir_close(d);
    }
    g_free(dir);
    g_free(base);
    g_free(pre);
}

static void s4_load_refuse(const char *fmt, ...) G_GNUC_PRINTF(1, 2) G_GNUC_NORETURN;
static void s4_load_refuse(const char *fmt, ...)
{
    va_list ap;
    char *m;

    va_start(ap, fmt);
    m = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    fprintf(stderr, "s4: mode=snapshot-load key=%.16s guard=REFUSED\n", s4_key_ready ? s4_key_hex : "?");
    fprintf(stderr, "s4: refused: %s\n", m);
    fprintf(stderr, "s4: the snapshot was not loaded and no part of its state was applied; this run does not fall back to a full boot\n");
    error_report("s4: snapshot load refused");
    exit(1);
}

static void s4_do_load(const char *spec)
{
    bool explicit_dev = g_str_has_suffix(spec, ".dev");
    char *dev, *ram, *bn;
    gchar *data = NULL, *rdata = NULL;
    gsize len = 0, rlen = 0;
    S4Key sk;
    size_t hl = 0;
    char err[512] = "", msg[8192], hexd[65], hexr[65];
    unsigned bad;
    int64_t t0 = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    const char *v, *hooks;
    uint64_t dev_bytes, ram_bytes;
    uint8_t keyh[32];
    GArray *blocks;
    QIOChannelBuffer *bioc;
    QEMUFile *f;
    int64_t save_virtual;

    if (!s4_key_ready) {
        s4_load_refuse("this process's key could not be built (%s)", s4_key_unsupported ? "unsupported command line" : "unknown");
    }
    s4_fault_or_die("load");
    if (explicit_dev) {
        dev = g_strdup(spec);
        ram = g_strdup_printf("%.*s.ram", (int)(strlen(spec) - 4), spec);
    } else {
        dev = s4_snap_path(spec, "dev");
        ram = s4_snap_path(spec, "ram");
    }
    bn = g_path_get_basename(dev);
    if (!g_file_get_contents(dev, &data, &len, NULL)) {
        fprintf(stderr, "s4: expected the device-state file %s\n", bn);
        if (!explicit_dev) {
            s4_list_siblings(spec);
        }
        s4_load_refuse("cannot read %s (missing, or no snapshot was saved for this image and environment set)", bn);
    }
    if (!s4h_parse((const uint8_t *)data, len, &sk, &hl, err, sizeof(err))) {
        s4_load_refuse("%s: %s", bn, err);
    }
    if (!s4k_get(&sk, "code.id")) {   /* a snapshot of a build before the code identity key; the comparer would only say "absent" */
        s4_load_refuse("%s was saved without a code identity (by a build that predates the code.id key), so it cannot be checked against this binary; "
                       "it must be re-saved from a full boot by this build", bn);
    }
    bad = s4k_compare(&sk, &s4_key, msg, sizeof(msg));
    if (bad) {
        fprintf(stderr, "s4: mode=snapshot-load key=%.16s guard=REFUSED (%u mismatching key%s, file %s)\n", s4_key_hex, bad, bad == 1 ? "" : "s", bn);
        s4_load_refuse("%u key(s) differ between %s and this process:\n%s", bad, bn, msg);
    }
    /* the meta pairs: all must be present and consistent with the bytes */
    v = s4k_get(&sk, "meta.key");
    if (!v || strcmp(v, s4_key_hex) != 0) {
        s4_load_refuse("%s: meta.key does not equal the key hash of the pairs", bn);
    }
    v = s4k_get(&sk, "meta.dev_bytes");
    dev_bytes = v ? strtoull(v, NULL, 10) : 0;
    if (!v || dev_bytes != len - hl) {
        s4_load_refuse("%s: device-state payload is %zu bytes, the header says %s (truncated or extended file)", bn, (size_t)(len - hl), v ? v : "?");
    }
    s4g_sha_hex(data + hl, len - hl, hexd);
    v = s4k_get(&sk, "meta.dev_sha256");
    if (!v || strcmp(v, hexd) != 0) {
        s4_load_refuse("%s: device-state payload digest mismatch (corrupt file)", bn);
    }
    if (!g_file_get_contents(ram, &rdata, &rlen, NULL)) {
        s4_load_refuse("cannot read the RAM file next to %s", bn);
    }
    v = s4k_get(&sk, "meta.ram_bytes");
    ram_bytes = v ? strtoull(v, NULL, 10) : 0;
    if (!v || ram_bytes != rlen) {
        s4_load_refuse("RAM file is %zu bytes, the header says %s (truncated or extended file)", (size_t)rlen, v ? v : "?");
    }
    s4g_sha_hex(rdata, rlen, hexr);
    v = s4k_get(&sk, "meta.ram_sha256");
    if (!v || strcmp(v, hexr) != 0) {
        s4_load_refuse("RAM file digest mismatch (corrupt file, or a RAM file of another save)");
    }
    v = s4k_get(&sk, "meta.items");
    if (!v || strtoul(v, NULL, 10) != s4_items->len) {
        s4_load_refuse("%s: %s items saved, this process has %u", bn, v ? v : "?", s4_items->len);
    }
    v = s4k_get(&sk, "meta.save_virtual_ns");
    if (!v) {
        s4_load_refuse("%s: no save point recorded", bn);
    }
    save_virtual = strtoll(v, NULL, 10);
    s4k_hash(&sk, keyh);
    blocks = g_array_new(false, false, sizeof(S4RamBlk));
    qemu_ram_foreach_block(s4_ram_collect_cb, blocks);
    if (!s4_ram_walk((const uint8_t *)rdata, rlen, keyh, blocks, false, err, sizeof(err))) {
        s4_load_refuse("%s", err);
    }
    hooks = s4k_get(&sk, "meta.hooks");
    if (hooks && strcmp(hooks, s4_hooks_text()) != 0) {
        fprintf(stderr, "s4: note: the hook timers differ from the saving run (saved: %s; now: %s): a continuation is bit-identical to a "
                "control full boot only when the control carries the same hook timers\n", hooks, s4_hooks_text());
    }
    v = s4k_get(&sk, "meta.save_at_ns");
    fprintf(stderr, "s4: mode=snapshot-load key=%.16s save_at=%s ns saved_at=%" PRId64 " ns guard=ok file=%s\n", s4_key_hex, v ? v : "?", save_virtual, bn);
    /* every check has passed: apply */
    s4_ram_walk((const uint8_t *)rdata, rlen, keyh, blocks, true, err, sizeof(err));
    bioc = qio_channel_buffer_new(len - hl ? len - hl : 1);
    qio_channel_write_all(QIO_CHANNEL(bioc), data + hl, len - hl, &error_abort);
    qio_channel_io_seek(QIO_CHANNEL(bioc), 0, SEEK_SET, &error_abort);
    f = qemu_file_new_input(QIO_CHANNEL(bioc));
    if (qemu_get_be32(f) != QEMU_VM_FILE_MAGIC || qemu_get_be32(f) != QEMU_VM_FILE_VERSION) {
        error_report("s4: bad device-state stream header in %s", bn);
        exit(1);
    }
    if (qemu_load_device_state(f) < 0) {
        error_report("s4: snapshot load failed (device state)");
        exit(1);
    }
    qemu_fclose(f);
    object_unref(OBJECT(bioc));
    if (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) != save_virtual) {
        error_report("s4: after the load the virtual clock is %" PRId64 " ns, the snapshot was saved at %" PRId64 " ns",
                     qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), save_virtual);
        exit(1);
    }
    qemu_log("s4: marker save-point\n");   /* same text as the saving run, so the -D logs can be aligned */
    fprintf(stderr, "s4: snapshot loaded, virtual clock now %" PRId64 " ns (host %" PRId64 " ms)\n", qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL),
            qemu_clock_get_ms(QEMU_CLOCK_REALTIME) - t0);
    g_array_free(blocks, true);
    s4k_free(&sk);
    g_free(data);
    g_free(rdata);
    g_free(dev);
    g_free(ram);
    g_free(bn);
}

static void s4_first_run_cb(void *opaque, bool running, RunState state)
{
    static bool done;

    if (!running || done) {
        return;
    }
    done = true;
    s4_finalize_key(s4_load_path || s4_save_prefix);
    if (s4_load_path) {
        s4_do_load(s4_load_path);
    } else if (s4_save_prefix) {
        char *dev = s4_snap_path(s4_save_prefix, "dev"), *bn = g_path_get_basename(dev);

        s4_fault_or_die("save");
        s4_save_check_existing(dev);
        fprintf(stderr, "s4: save armed: key=%.16s save_at=%" PRId64 " ns file=%s\n", s4_key_hex, s4_save_at_ns, bn);
        g_free(dev);
        g_free(bn);
    } else {
        fprintf(stderr, "s4: mode=full key=%.16s%s\n", s4_key_ready ? s4_key_hex : "?", s4_key_unsupported ? " (no key: unsupported command line)" : "");
    }
}

static void s4_run_state_cb(void *opaque, bool running, RunState state)
{
    static bool done, stopped_done;

    if (!running && !stopped_done && getenv("OURS_S4_DIGEST_AT_STOP") && state == RUN_STATE_PAUSED) {
        stopped_done = true;
        fprintf(stderr, "s4: vCPUs paused at virtual %" PRId64 " ns\n", qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        s4_digest("at-stop");
    }
    if (running && !done && getenv("OURS_S4_DIGEST_ON_LOAD")) {
        done = true;
        fprintf(stderr, "s4: first resume at virtual %" PRId64 " ns\n", qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        s4_digest("first-resume");
    }
}

typedef struct S4DevMap {
    const char *type;
    void (*reg)(const char *name, void *base);
} S4DevMap;

static const S4DevMap s4_devmap[] = {
    { "ours-nand-ctrl", s4_reg_OursNandState },
    { "ours-regstub", s4_reg_OursRegstub },
    { "ots-imu", s4_reg_OtsImuState },
    { "ots-knob", s4_reg_OtsKnobState },
    { "ots-regdev", s4_reg_OtsRegdevState },
    { "max17335", s4_reg_Max17335State },
    { "miband-gpio-button", s4_reg_GpioButtonState },
};

typedef struct S4DevRec {
    char *path;
    Object *obj;
    const S4DevMap *map;
} S4DevRec;

static int s4_dev_collect(Object *obj, void *opaque)
{
    GPtrArray *a = opaque;

    for (unsigned i = 0; i < G_N_ELEMENTS(s4_devmap); i++) {
        if (object_dynamic_cast(obj, s4_devmap[i].type) &&
            strcmp(object_get_typename(obj), s4_devmap[i].type) == 0) {
            S4DevRec *r = g_new0(S4DevRec, 1);
            r->path = object_get_canonical_path(obj);
            r->obj = obj;
            r->map = &s4_devmap[i];
            g_ptr_array_add(a, r);
        }
    }
    return 0;
}

static gint s4_dev_cmp(gconstpointer a, gconstpointer b)
{
    return strcmp((*(S4DevRec **)a)->path, (*(S4DevRec **)b)->path);
}

/* hooks implemented next to the state they save (declared here, defined in the owning files) */
void ours_air_s4_register(void);
void ours_nand_s4_register(void);

static void s4_save_install(void)
{
    const char *e = getenv("OURS_S4_SAVE_AT");
    char *colon;
    S4Ctl *c;

    if (!e || !*e || getenv("OURS_S4_LOAD")) {
        return;
    }
    c = g_new0(S4Ctl, 1);
    c->kind = 3;
    c->ns = (int64_t)llround(strtod(e, NULL) * 1e6);
    c->ms = c->ns / 1000000;
    colon = strchr(e, ':');
    c->path = colon && strcmp(colon + 1, "none") != 0 ? g_strdup(colon + 1) : NULL;
    if (colon && !colon[1]) {
        error_report("s4: OURS_S4_SAVE_AT has an empty path prefix");
        exit(1);
    }
    s4_save_prefix = g_strdup(c->path);
    s4_save_at_ns = c->ns;
    c->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, s4_ctl_fire, c);
    timer_mod_ns(c->timer, c->ns);
}

void s4_register_lcdc_obj(void *p, size_t size)
{
    (void)size;
    s4_reg_OursLcdc("ours-lcdc", p);
}

void s4_register_machine_objects(void *ms, size_t ms_size, void *panel, void *bridge, S4FaultCheck faults, void *faults_opaque)
{
    GPtrArray *devs;

    if (!s4_enabled()) {
        size_t nl = 0;
        const char *orphan = s4g_orphan_switch(environ, &nl);

        if (orphan) {   /* S5 D2: a snapshot switch without OURS_S4 would be ignored and the run would silently boot in full */
            error_report("s4: %.*s is set but OURS_S4 is unset, 0 or empty, so the snapshot code is off and the run would boot in full from reset; set OURS_S4=1 or remove the variable",
                         (int)nl, orphan);
            exit(1);
        }
        return;
    }
    if (s4_registered) {
        return;
    }
    if (ms_size != S4_Best1700MachineState_SIZE) {
        error_report("s4: machine struct size %zu differs from the generated table (%d); regenerate with scripts/s4-tables/gen_all.sh",
                     ms_size, S4_Best1700MachineState_SIZE);
        exit(1);
    }
    s4_registered = true;
    s4_machine = ms;
    s4_fault_cb = faults;
    s4_fault_opaque = faults_opaque;
    if (!s4_items) {
        s4_items = g_ptr_array_new();
    }
    s4_reg_Best1700MachineState("machine", ms);
    if (panel) {
        s4_reg_MiBandPanelDevice("panel", panel);
    }
    if (bridge) {
        s4_reg_MiBandDisplayBridge("display-bridge", bridge);
    }
    devs = g_ptr_array_new();
    object_child_foreach_recursive(object_get_root(), s4_dev_collect, devs);
    g_ptr_array_sort(devs, s4_dev_cmp);
    for (unsigned i = 0; i < devs->len; i++) {
        S4DevRec *r = g_ptr_array_index(devs, i);
        char *nm = g_strdup_printf("%s@%s", r->map->type, r->path);
        r->map->reg(nm, r->obj);
        g_free(nm);
    }
    g_ptr_array_free(devs, true);
    ours_air_s4_register();
    ours_nand_s4_register();
    s4_register("memory-map", s4_mr_xfer, NULL);
    s4_register("armv7m-dwt", s4_dwt_xfer, NULL);
    s4_register("rr-scheduler", s4_rr_xfer, NULL);
    ours_lenient_s4_register();
    s4_register("ours-hb-count", ours_hb_s4_xfer, NULL);
    s4_register("bes-rtc", bes_rtc_s4_xfer, NULL);
    s4_register("pc-hook-counts", ours_pch_s4_xfer, NULL);
    register_savevm_live("s4", 0, 1, &s4_handlers, NULL);
    if (getenv("OURS_S4_DIGEST_ON_LOAD") || getenv("OURS_S4_DIGEST_AT_STOP")) {
        qemu_add_vm_change_state_handler(s4_run_state_cb, NULL);
    }
    if (getenv("OURS_S4_LOAD") && *getenv("OURS_S4_LOAD")) {
        s4_load_path = g_strdup(getenv("OURS_S4_LOAD"));
    }
    qemu_add_vm_change_state_handler(s4_first_run_cb, NULL);   /* S5: the key is built at the first vm_start (also in full-boot runs) */
    s4_save_install();
    if (s4_load_path || s4_save_prefix) {
        s4_fault_or_die(s4_load_path ? "load" : "save");   /* an armed H58 / H59 option: refuse before the guest runs */
    }
    s4_ctl_install("OURS_S4_STOP_AT", 0);
    s4_ctl_install("OURS_S4_QUIT_AT", 1);
    s4_ctl_install("OURS_S4_DIGEST_AT", 2);
    fprintf(stderr, "s4: snapshot section registered (%u items)\n", s4_items->len);
}

void s4_xfer_ptimer_vmsd(S4IO *io, void *ptimer)
{
    s4_xfer_vmsd(io, &vmstate_ptimer, ptimer);
}
