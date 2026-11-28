/* SPDX-License-Identifier: GPL-2.0-or-later */
/* ours_fwprofile: the QEMU side of the firmware profile reader, see ours_fwprofile.h. */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "ours_fwprofile.h"
#include "ours_fwprofile_core.h"
#include "s4_snapshot.h"

#define FWP_MAX_FILE (64 * 1024)

static FwpSet fwp_set;
static int fwp_state;           /* 0 not read yet, 1 loaded, -1 no profile */
static const char *fwp_path;

static void fwp_load(void)
{
    const char *path = getenv("OURS_FW_PROFILE");
    char err[160];
    char *buf;
    size_t n;
    FILE *f;

    if (fwp_state) {
        return;
    }
    if (!path || !*path) {
        fwp_state = -1;
        return;
    }
    fwp_path = path;
    f = fopen(path, "rb");
    if (!f) {
        error_report("OURS_FW_PROFILE: cannot open %s", path);
        exit(1);
    }
    buf = g_malloc(FWP_MAX_FILE + 1);
    n = fread(buf, 1, FWP_MAX_FILE + 1, f);
    fclose(f);
    if (n > FWP_MAX_FILE) {
        error_report("OURS_FW_PROFILE: %s is larger than %d bytes", path, FWP_MAX_FILE);
        exit(1);
    }
    if (fwp_parse(&fwp_set, buf, n, err, sizeof(err)) < 0) {
        error_report("OURS_FW_PROFILE: %s: %s", path, err);
        exit(1);
    }
    s4_note_image("fw-profile", buf, n);   /* S5: the profile changes what the guest sees, so it is part of the snapshot key */
    g_free(buf);
    fwp_state = 1;
    {
        char names[FWP_MAX_KEYS * FWP_KEYLEN + 1];   /* every name fits: at most FWP_MAX_KEYS keys of < FWP_KEYLEN characters and a comma */
        int count = fwp_count_placeholders(&fwp_set, names, sizeof(names));

        if (count) {
            warn_report("OURS_FW_PROFILE: %s: %d key(s) still read %s (%s); features that need them stay off or stop with a message",
                        path, count, FWP_PLACEHOLDER, names);
        }
    }
}

bool ours_fwprofile_loaded(void)
{
    fwp_load();
    return fwp_state > 0;
}

size_t ours_fwprofile_u64_list(const char *key, uint64_t *out, size_t max)
{
    int n;

    fwp_load();
    if (fwp_state < 0) {
        return 0;
    }
    n = fwp_list(fwp_find(&fwp_set, key), out, max);
    if (n < 0) {
        error_report("OURS_FW_PROFILE: %s: key '%s' has more than %zu values", fwp_path, key, max);
        exit(1);
    }
    return (size_t)n;
}

bool ours_fwprofile_u64(const char *key, uint64_t *out)
{
    int r;

    fwp_load();
    if (fwp_state < 0) {
        return false;
    }
    r = fwp_u64(fwp_find(&fwp_set, key), out);
    if (r < 0) {
        error_report("OURS_FW_PROFILE: %s: key '%s' needs a single integer, not an array", fwp_path, key);
        exit(1);
    }
    return r == 1;
}

int ours_fwprofile_u64_pairs(const char *key, uint64_t out[][2], size_t max_pairs)
{
    int n;

    fwp_load();
    if (fwp_state < 0) {
        return 0;
    }
    n = fwp_pairs(fwp_find(&fwp_set, key), out, max_pairs);
    if (n == -1) {
        error_report("OURS_FW_PROFILE: %s: key '%s' needs an even number of integers (pairs)", fwp_path, key);
        exit(1);
    }
    if (n == -2) {
        error_report("OURS_FW_PROFILE: %s: key '%s' has more than %zu pairs", fwp_path, key, max_pairs);
        exit(1);
    }
    return n;
}

/* A key that is in the profile but holds no single integer (a string such as the template's marker, or an empty array), read by
 * a feature that is switched on: a fatal error that names the feature and the key. */
static G_NORETURN void fwp_not_an_integer(const char *feature, const FwpEntry *e, bool optional)
{
    if (fwp_is_placeholder(e)) {
        error_report("%s needs the firmware profile key '%s', which still reads %s in %s (fill it in%s; see docs/fwprofile.md)",
                     feature, e->key, FWP_PLACEHOLDER, fwp_path, optional ? ", or remove the key" : "");
    } else if (e->is_str) {
        error_report("%s: the firmware profile key '%s' in %s reads \"%s\", which is not a number (see docs/fwprofile.md)",
                     feature, e->key, fwp_path, e->s);
    } else {
        error_report("%s: the firmware profile key '%s' in %s holds no integer (see docs/fwprofile.md)", feature, e->key, fwp_path);
    }
    exit(1);
}

uint64_t ours_fwprofile_require_u64(const char *feature, const char *key)
{
    uint64_t v;

    if (!ours_fwprofile_u64(key, &v)) {
        const FwpEntry *e = fwp_state > 0 ? fwp_find(&fwp_set, key) : NULL;

        if (e) {
            fwp_not_an_integer(feature, e, false);
        }
        error_report("%s needs the firmware profile key '%s' (set OURS_FW_PROFILE to a profile file; see docs/fwprofile.md)%s%s",
                     feature, key, fwp_path ? "; the profile in use is " : "", fwp_path ? fwp_path : "");
        exit(1);
    }
    return v;
}

bool ours_fwprofile_opt_u64(const char *feature, const char *key, uint64_t *out)
{
    const FwpEntry *e;

    if (ours_fwprofile_u64(key, out)) {
        return true;
    }
    e = fwp_state > 0 ? fwp_find(&fwp_set, key) : NULL;
    if (e) {
        fwp_not_an_integer(feature, e, true);
    }
    return false;
}
