/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ours-regstub: a flat read-back register file with access tracing.
 *
 * HARNESS ASSUMPTION, not a model of any real block: it exists so the guest
 * can complete read-modify-write sequences on a region whose hardware we
 * have not identified yet (first use: a 4 KiB block in the controller window
 * that the guest's controller-start helper touches before it releases the
 * controller core; its address is a firmware profile value, docs/fwprofile.md).
 * Every word reads back what was last written
 * (reset value 0).  No side effects, no IRQ.  The guest-visible behaviour is
 * only as faithful as "storage"; anything that polls for a hardware-set bit
 * will not see it set.
 *
 * Environment: OURS_REGSTUB_TRACE=1 logs the first 256 accesses per instance
 * to stderr (offset, size, value, guest PC is not available here).
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "hw/sysbus.h"
#include "ours_regstub.h"
#include "ours_fwprofile.h"
#include "s4_snapshot.h"

#define TYPE_OURS_REGSTUB "ours-regstub"
OBJECT_DECLARE_SIMPLE_TYPE(OursRegstub, OURS_REGSTUB)

struct OursRegstub {
    SysBusDevice parent_obj;
    MemoryRegion mr;
    char *label;
    hwaddr base;
    uint32_t size;
    uint8_t *store;
    int trace;
    uint32_t logged;
    bool latch_logged;
};

#define TRACE_LIMIT 256

static uint64_t regstub_read(void *opaque, hwaddr off, unsigned size)
{
    OursRegstub *s = opaque;
    uint64_t v = 0;

    if (off + size <= s->size) {
        memcpy(&v, s->store + off, size);   /* host is little-endian */
    }
    if (s->trace && s->logged < TRACE_LIMIT) {
        s->logged++;
        fprintf(stderr, "ours-regstub %s: R +0x%04x/%u = 0x%08x\n",
                s->label, (unsigned)off, size, (unsigned)v);
    }
    return v;
}

/*
 * Self-clearing bit latch.  HARNESS ASSUMPTION: a list of (absolute word address, bit number)
 * pairs makes that one bit read back as clear right after the guest writes the word, i.e. a
 * command bit whose hardware action "completes instantly".  It invents completion behaviour for
 * a block we have not identified, so each entry needs an explicit decision and every result
 * produced with it must be tagged "observed with the latch".
 *
 * The pairs come from the user: the environment variable OURS_SELFCLEAR="addr:bit,..." when it
 * is set, otherwise the firmware profile key btc.selfclear (docs/fwprofile.md).  With neither,
 * no bit self-clears.  The list is read once.
 */
#define SELFCLEAR_MAX 16

static struct {
    bool loaded;
    unsigned n;
    uint64_t addr[SELFCLEAR_MAX];
    unsigned bit[SELFCLEAR_MAX];
} selfclear;

static void selfclear_load(void)
{
    const char *e = getenv("OURS_SELFCLEAR");

    selfclear.loaded = true;
    if (e && *e) {
        gchar **items = g_strsplit(e, ",", -1);

        for (gchar **it = items; *it && selfclear.n < SELFCLEAR_MAX; it++) {
            char *end = NULL;
            unsigned long long addr = strtoull(*it, &end, 0);

            if (end && *end == ':') {
                selfclear.addr[selfclear.n] = addr;
                selfclear.bit[selfclear.n] = strtoul(end + 1, NULL, 0);
                selfclear.n++;
            }
        }
        g_strfreev(items);
    } else {
        uint64_t pairs[SELFCLEAR_MAX][2];
        int n = ours_fwprofile_u64_pairs("btc.selfclear", pairs, SELFCLEAR_MAX);

        for (int i = 0; i < n; i++) {
            selfclear.addr[selfclear.n] = pairs[i][0];
            selfclear.bit[selfclear.n] = (unsigned)pairs[i][1];
            selfclear.n++;
        }
    }
}

static void regstub_selfclear(OursRegstub *s, hwaddr off, unsigned size)
{
    if (!selfclear.loaded) {
        selfclear_load();
    }
    if (!selfclear.n || size != 4) {
        return;
    }
    for (unsigned i = 0; i < selfclear.n; i++) {
        unsigned bit = selfclear.bit[i];
        uint32_t w;

        if (selfclear.addr[i] != s->base + off || bit > 31) {
            continue;
        }
        memcpy(&w, s->store + off, 4);
        if (w & (1u << bit)) {
            w &= ~(1u << bit);
            memcpy(s->store + off, &w, 4);
            if (!s->latch_logged) {
                s->latch_logged = true;
                fprintf(stderr, "ours-latch HARNESS-ASSUMPTION H30 self-clear "
                        "0x%" PRIx64 " bit %u (completes instantly)\n", selfclear.addr[i], bit);
            }
        }
    }
}

static void regstub_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    OursRegstub *s = opaque;

    if (off + size <= s->size) {
        memcpy(s->store + off, &v, size);
        regstub_selfclear(s, off, size);
    }
    if (s->trace && s->logged < TRACE_LIMIT) {
        s->logged++;
        fprintf(stderr, "ours-regstub %s: W +0x%04x/%u = 0x%08x\n",
                s->label, (unsigned)off, size, (unsigned)v);
    }
}

static const MemoryRegionOps regstub_ops = {
    .read = regstub_read,
    .write = regstub_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void regstub_realize(DeviceState *dev, Error **errp)
{
    OursRegstub *s = OURS_REGSTUB(dev);
    const char *t = getenv("OURS_REGSTUB_TRACE");

    s->trace = t ? atoi(t) : 0;
    s->store = g_malloc0(s->size);
    memory_region_init_io(&s->mr, OBJECT(dev), &regstub_ops, s,
                          "ours-regstub", s->size);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->mr);
}

static void regstub_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = regstub_realize;
    dc->desc = "ours read-back register file (harness assumption H24)";
    dc->user_creatable = false;
}

static const TypeInfo regstub_types[] = {
    {
        .name = TYPE_OURS_REGSTUB,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(OursRegstub),
        .class_init = regstub_class_init,
    },
};

DEFINE_TYPES(regstub_types)

void ours_regstub_create(MemoryRegion *space, hwaddr base, uint32_t size,
                         const char *label)
{
    DeviceState *dev = qdev_new(TYPE_OURS_REGSTUB);
    OursRegstub *s = OURS_REGSTUB(dev);

    s->base = base;
    s->size = size;
    s->label = g_strdup(label);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    memory_region_add_subregion_overlap(space, base,
                                        sysbus_mmio_get_region(SYS_BUS_DEVICE(dev), 0),
                                        3);
}

/*
 * ours_regstub_create_from_env: map extra read-back register stubs listed in
 * OURS_REGSTUB_EXTRA as "base:size[,base:size...]" (hex or decimal), so new
 * unmapped blocks can be added per run without rebuilding.  Same HARNESS
 * ASSUMPTION as ours_regstub_create().
 */
void ours_regstub_create_from_env(const char *envname, MemoryRegion *space)
{
    const char *e = getenv(envname);
    gchar **items, **it;

    if (!e || !*e) {
        return;
    }
    items = g_strsplit(e, ",", -1);
    for (it = items; *it; it++) {
        char *end = NULL;
        unsigned long long base = strtoull(*it, &end, 0);

        if (end && *end == ':') {
            unsigned long size = strtoul(end + 1, NULL, 0);

            if (size) {
                gchar *label = g_strdup_printf("%s-%llx", envname, base);

                ours_regstub_create(space, base, size, label);
                fprintf(stderr, "ours-regstub: extra stub %s size 0x%lx\n",
                        label, size);
                g_free(label);
            }
        }
    }
    g_strfreev(items);
}

/*
 * ours_regstub_create_from_profile: map the read-back register stubs the user listed under the
 * firmware profile key btc.regstub, as (base, size) pairs.  Same HARNESS ASSUMPTION as
 * ours_regstub_create().  Returns how many stubs were mapped; 0 without a profile or key.
 */
int ours_regstub_create_from_profile(const char *key, MemoryRegion *space)
{
    uint64_t pairs[8][2];
    int n = ours_fwprofile_u64_pairs(key, pairs, G_N_ELEMENTS(pairs));
    int made = 0;

    for (int i = 0; i < n; i++) {
        if (pairs[i][1] && pairs[i][1] <= UINT32_MAX) {
            gchar *label = g_strdup_printf("%s-%" PRIx64, key, pairs[i][0]);

            ours_regstub_create(space, pairs[i][0], (uint32_t)pairs[i][1], label);
            fprintf(stderr, "ours-regstub: profile stub %s size 0x%" PRIx64 "\n", label, pairs[i][1]);
            g_free(label);
            made++;
        }
    }
    return made;
}

/*
 * Lenient mode for the model's fail-closed BTC/BTH register devices.
 * HARNESS ASSUMPTION: with OURS_LENIENT=tok1,tok2,... (tokens: modem, baseband,
 * aon, power, bthpower, gpio, cpudump, cmu) an access the model would reject
 * as "unsupported" is instead accepted: writes are remembered, reads return
 * the last value written to that offset (0 if none).  This is a read-back
 * latch, not a model of the hardware; polls for hardware-set bits will not see
 * them set.  Every distinct (device, direction, offset) is logged once to
 * stderr as "ours-lenient HARNESS-ASSUMPTION ...", which is the list to report.
 */
#include "best1700_btc_lenient.h"

static GHashTable *lenient_shadow;   /* "dev:off" -> uint64_t* */
static GHashTable *lenient_seen;     /* "dev:rw:off" -> 1 */
static char *lenient_env;

bool ours_lenient_on(const char *dev)
{
    gchar **t, **p;
    bool on = false;

    if (!lenient_env) {
        const char *e = getenv("OURS_LENIENT");

        lenient_env = g_strdup(e ? e : "");
    }
    t = g_strsplit(lenient_env, ",", -1);
    for (p = t; *p; p++) {
        if (!strcmp(*p, dev)) {
            on = true;
            break;
        }
    }
    g_strfreev(t);
    return on;
}

static void lenient_note(const char *dev, bool write, hwaddr off, uint64_t v)
{
    gchar *k;

    if (!lenient_seen) {
        lenient_seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    }
    k = g_strdup_printf("%s:%c:%" HWADDR_PRIx, dev, write ? 'W' : 'R', off);
    if (g_hash_table_contains(lenient_seen, k)) {
        g_free(k);
        return;
    }
    g_hash_table_insert(lenient_seen, k, GINT_TO_POINTER(1));
    fprintf(stderr, "ours-lenient HARNESS-ASSUMPTION H26 %s %c off=0x%" HWADDR_PRIx
            " val=0x%" PRIx64 "\n", dev, write ? 'W' : 'R', off, v);
}

MemTxResult ours_lenient_access(const char *dev, hwaddr off, bool write,
                                uint64_t value)
{
    gchar *k;

    if (!lenient_shadow) {
        lenient_shadow = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    }
    if (write) {
        uint64_t *slot;

        k = g_strdup_printf("%s:%" HWADDR_PRIx, dev, off);
        slot = g_hash_table_lookup(lenient_shadow, k);
        if (!slot) {
            slot = g_new0(uint64_t, 1);
            g_hash_table_insert(lenient_shadow, k, slot);
        } else {
            g_free(k);
        }
        *slot = value;
    }
    lenient_note(dev, write, off, value);
    return MEMTX_OK;
}

/* S4: the lenient read-back latch is behavioural state (a later read returns the last written value), the seen-set only decides which
 * "ours-lenient" lines are still printed.  Both are written as sorted key lists so that a snapshot is reproducible. */
static gint s4_cmp_keys(gconstpointer a, gconstpointer b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static void s4_xfer_str(S4IO *io, char **k)
{
    uint32_t n = *k ? strlen(*k) : 0;

    s4_xfer(io, &n, 4);
    if (s4_loading(io)) {
        *k = g_malloc(n + 1);
        (*k)[n] = 0;
    }
    s4_xfer(io, *k, n);
}

static void s4_lenient_table(S4IO *io, GHashTable **tbl, bool has_val, GDestroyNotify kd, GDestroyNotify vd)
{
    uint32_t n = 0;

    if (!s4_loading(io)) {
        GPtrArray *keys = g_ptr_array_new();
        GHashTableIter it;
        gpointer k, v;

        if (*tbl) {
            g_hash_table_iter_init(&it, *tbl);
            while (g_hash_table_iter_next(&it, &k, &v)) {
                g_ptr_array_add(keys, k);
            }
            g_ptr_array_sort(keys, s4_cmp_keys);
        }
        n = keys->len;
        s4_xfer(io, &n, 4);
        for (uint32_t i = 0; i < n; i++) {
            char *kk = g_ptr_array_index(keys, i);
            s4_xfer_str(io, &kk);
            if (has_val) {
                s4_xfer(io, g_hash_table_lookup(*tbl, kk), 8);
            }
        }
        g_ptr_array_free(keys, true);
        return;
    }
    if (*tbl) {
        g_hash_table_remove_all(*tbl);
    }
    s4_xfer(io, &n, 4);
    if (n && !*tbl) {
        *tbl = g_hash_table_new_full(g_str_hash, g_str_equal, kd, vd);
    }
    for (uint32_t i = 0; i < n; i++) {
        char *kk = NULL;
        uint64_t *val = NULL;

        s4_xfer_str(io, &kk);
        if (has_val) {
            val = g_new0(uint64_t, 1);
            s4_xfer(io, val, 8);
        }
        g_hash_table_insert(*tbl, kk, has_val ? (gpointer)val : GINT_TO_POINTER(1));
    }
}

static void ours_lenient_s4_xfer(S4IO *io, void *opaque)
{
    s4_lenient_table(io, &lenient_shadow, true, g_free, g_free);
    s4_lenient_table(io, &lenient_seen, false, g_free, NULL);
}

void ours_lenient_s4_register(void)
{
    s4_register("ours-lenient", ours_lenient_s4_xfer, NULL);
}

MemTxResult ours_lenient_rd_site(const char *dev, hwaddr off, uint64_t *value,
                                 MemTxResult r)
{
    if (r == MEMTX_OK) {
        gchar *k = g_strdup_printf("%s:%" HWADDR_PRIx, dev, off);
        uint64_t *slot = lenient_shadow ? g_hash_table_lookup(lenient_shadow, k) : NULL;

        *value = slot ? *slot : 0;
        g_free(k);
    }
    return r;
}

/*
 * ours_nor_tail_create: a read-only window of erased flash (0xff) directly after the end of the
 * AP flash window, in the non-cached view.  HARNESS ASSUMPTION: no image covers these bytes and
 * the hardware behind them is not established.  A guest copy that starts inside the window and
 * runs past its end reads this erased fill instead of faulting.  The size is a user value
 * (firmware profile key nor.tail_size, docs/fwprofile.md); the base follows from the window the
 * machine already maps, so no guest address is typed anywhere.
 */
void ours_nor_tail_create(MemoryRegion *space, hwaddr base, uint64_t size)
{
    MemoryRegion *mr = g_new0(MemoryRegion, 1);

    memory_region_init_ram(mr, NULL, "ours-nor-tail", size, &error_fatal);
    memset(memory_region_get_ram_ptr(mr), 0xff, size);
    memory_region_set_readonly(mr, true);
    memory_region_add_subregion_overlap(space, base, mr, 3);
    fprintf(stderr, "ours-nor-tail: HARNESS-ASSUMPTION read-only erased flash at 0x%" HWADDR_PRIx
            " size 0x%" PRIx64 "\n", base, size);
}

/* S5 build-time layout guard (generated by scripts/s4-tables/gen_all.sh together with hw/arm/s4_tables.inc) */
#include "s4_asserts_ours_regstub.inc"
