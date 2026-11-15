/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ours_fwprofile_core: parser of the firmware PROFILE file (libc only, no QEMU include).
 *
 * A few model behaviours depend on values that belong to one firmware release (where a
 * status table sits in a guest image, which windows a guest expects to be backed).  The
 * emulator does not carry such values.  The user supplies them in a small JSON file whose
 * path is given in the environment variable OURS_FW_PROFILE; the image builder tool writes
 * that file next to the images it builds.  The keys are documented in docs/fwprofile.md.
 *
 * Grammar: one JSON object.  Keys are short ASCII names ([a-z0-9._-]).  A value is
 *   - a non-negative decimal integer,
 *   - a string (a hexadecimal number is written as the string "0x1234"), or
 *   - an array of such integers or hexadecimal strings (at most FWP_MAX_VALS elements).
 * Nested objects, negative numbers, floating point, true/false/null and duplicate keys are
 * rejected.  This header is libc only so that a stand-alone host test compiles the same code.
 */
#ifndef OURS_FWPROFILE_CORE_H
#define OURS_FWPROFILE_CORE_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>

#define FWP_MAX_KEYS 64
#define FWP_MAX_VALS 16
#define FWP_KEYLEN   48
#define FWP_STRLEN   96
/* The image builder's template writes this text in place of every value only the user can supply. */
#define FWP_PLACEHOLDER "FILL-IN"

typedef struct FwpEntry {
    char key[FWP_KEYLEN];
    bool is_str;                 /* a string that is not a number */
    int n;                       /* number of integers in v[] */
    uint64_t v[FWP_MAX_VALS];
    char s[FWP_STRLEN];          /* the text when is_str */
} FwpEntry;

typedef struct FwpSet {
    int n;
    FwpEntry e[FWP_MAX_KEYS];
} FwpSet;

typedef struct FwpCur {
    const char *p, *end, *base;
    char *err;
    size_t errn;
} FwpCur;

static inline int fwp_fail(FwpCur *c, const char *what)
{
    snprintf(c->err, c->errn, "%s at byte %d", what, (int)(c->p - c->base));
    return -1;
}

static inline void fwp_ws(FwpCur *c)
{
    while (c->p < c->end && (*c->p == ' ' || *c->p == '\t' || *c->p == '\n' || *c->p == '\r')) {
        c->p++;
    }
}

/* digits with an optional 0x prefix, whole token must be consumed; no sign, at most 64 bits */
static inline int fwp_num(const char *s, size_t n, uint64_t *out)
{
    uint64_t v = 0;
    unsigned base = 10;
    size_t i = 0;

    if (n > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        base = 16;
        i = 2;
    }
    if (i == n) {
        return -1;
    }
    for (; i < n; i++) {
        unsigned d;
        char ch = s[i];
        if (ch >= '0' && ch <= '9') {
            d = ch - '0';
        } else if (base == 16 && ch >= 'a' && ch <= 'f') {
            d = ch - 'a' + 10;
        } else if (base == 16 && ch >= 'A' && ch <= 'F') {
            d = ch - 'A' + 10;
        } else {
            return -1;
        }
        if (v > (UINT64_MAX - d) / base) {
            return -1;
        }
        v = v * base + d;
    }
    *out = v;
    return 0;
}

/* a string without escapes: copies up to cap-1 bytes, returns its length or -1 */
static inline int fwp_str(FwpCur *c, char *dst, size_t cap)
{
    size_t n = 0;

    if (c->p >= c->end || *c->p != '"') {
        return fwp_fail(c, "expected a string");
    }
    c->p++;
    while (c->p < c->end && *c->p != '"') {
        if (*c->p == '\\' || (unsigned char)*c->p < 0x20) {
            return fwp_fail(c, "escape or control character in a string");
        }
        if (n + 1 >= cap) {
            return fwp_fail(c, "string too long");
        }
        dst[n++] = *c->p++;
    }
    if (c->p >= c->end) {
        return fwp_fail(c, "unterminated string");
    }
    c->p++;
    dst[n] = 0;
    return (int)n;
}

/* one scalar: decimal integer or string; a string that parses as a number is stored as a number */
static inline int fwp_scalar(FwpCur *c, FwpEntry *e, bool in_array)
{
    uint64_t val;

    if (c->p < c->end && *c->p == '"') {
        char tmp[FWP_STRLEN];
        int n = fwp_str(c, tmp, sizeof(tmp));
        if (n < 0) {
            return -1;
        }
        if (fwp_num(tmp, (size_t)n, &val) == 0) {
            if (e->n >= FWP_MAX_VALS) {
                return fwp_fail(c, "too many values");
            }
            e->v[e->n++] = val;
            return 0;
        }
        if (in_array) {
            return fwp_fail(c, "array element is not a number");
        }
        e->is_str = true;
        snprintf(e->s, sizeof(e->s), "%s", tmp);
        return 0;
    } else {
        const char *s = c->p;
        while (c->p < c->end && *c->p >= '0' && *c->p <= '9') {
            c->p++;
        }
        if (c->p == s || fwp_num(s, (size_t)(c->p - s), &val) < 0) {
            return fwp_fail(c, "expected a non-negative integer or a string");
        }
        if (e->n >= FWP_MAX_VALS) {
            return fwp_fail(c, "too many values");
        }
        e->v[e->n++] = val;
        return 0;
    }
}

/* returns 0 and fills set, or -1 with a message in err */
static inline int fwp_parse(FwpSet *set, const char *text, size_t len, char *err, size_t errn)
{
    FwpCur c = { text, text + len, text, err, errn };

    memset(set, 0, sizeof(*set));
    fwp_ws(&c);
    if (c.p >= c.end || *c.p != '{') {
        return fwp_fail(&c, "expected '{'");
    }
    c.p++;
    fwp_ws(&c);
    if (c.p < c.end && *c.p == '}') {
        c.p++;
    } else {
        for (;;) {
            FwpEntry *e;
            fwp_ws(&c);
            if (set->n >= FWP_MAX_KEYS) {
                return fwp_fail(&c, "too many keys");
            }
            e = &set->e[set->n];
            if (fwp_str(&c, e->key, sizeof(e->key)) < 0) {
                return -1;
            }
            if (!e->key[0]) {
                return fwp_fail(&c, "empty key");
            }
            for (const char *k = e->key; *k; k++) {
                if (!((*k >= 'a' && *k <= 'z') || (*k >= '0' && *k <= '9') || *k == '.' || *k == '_' || *k == '-')) {
                    return fwp_fail(&c, "key has a character outside [a-z0-9._-]");
                }
            }
            for (int i = 0; i < set->n; i++) {
                if (!strcmp(set->e[i].key, e->key)) {
                    return fwp_fail(&c, "duplicate key");
                }
            }
            fwp_ws(&c);
            if (c.p >= c.end || *c.p != ':') {
                return fwp_fail(&c, "expected ':'");
            }
            c.p++;
            fwp_ws(&c);
            if (c.p < c.end && *c.p == '[') {
                c.p++;
                fwp_ws(&c);
                if (c.p < c.end && *c.p == ']') {
                    c.p++;
                } else {
                    for (;;) {
                        fwp_ws(&c);
                        if (fwp_scalar(&c, e, true) < 0) {
                            return -1;
                        }
                        fwp_ws(&c);
                        if (c.p < c.end && *c.p == ',') {
                            c.p++;
                            continue;
                        }
                        if (c.p < c.end && *c.p == ']') {
                            c.p++;
                            break;
                        }
                        return fwp_fail(&c, "expected ',' or ']'");
                    }
                }
            } else if (fwp_scalar(&c, e, false) < 0) {
                return -1;
            }
            set->n++;
            fwp_ws(&c);
            if (c.p < c.end && *c.p == ',') {
                c.p++;
                continue;
            }
            if (c.p < c.end && *c.p == '}') {
                c.p++;
                break;
            }
            return fwp_fail(&c, "expected ',' or '}'");
        }
    }
    fwp_ws(&c);
    if (c.p != c.end) {
        return fwp_fail(&c, "text after the closing '}'");
    }
    return 0;
}

static inline const FwpEntry *fwp_find(const FwpSet *set, const char *key)
{
    for (int i = 0; i < set->n; i++) {
        if (!strcmp(set->e[i].key, key)) {
            return &set->e[i];
        }
    }
    return NULL;
}

/* True when the entry is the template's "not filled in yet" marker. */
static inline bool fwp_is_placeholder(const FwpEntry *e)
{
    return e && e->is_str && !strcmp(e->s, FWP_PLACEHOLDER);
}

/* How many keys still carry the marker; the first few names are copied to names (comma separated). */
static inline int fwp_count_placeholders(const FwpSet *set, char *names, size_t cap)
{
    int count = 0;
    size_t used = 0;

    if (cap) {
        names[0] = 0;
    }
    for (int i = 0; i < set->n; i++) {
        if (!fwp_is_placeholder(&set->e[i])) {
            continue;
        }
        count++;
        if (cap && used + strlen(set->e[i].key) + 2 < cap) {
            used += (size_t)snprintf(names + used, cap - used, "%s%s", used ? "," : "", set->e[i].key);
        }
    }
    return count;
}

/*
 * A key that holds (first, second) integer pairs, flattened: [a0, b0, a1, b1, ...].
 * Returns the number of pairs stored in out, 0 when the entry is absent, is a string or is empty,
 * -1 when the number of integers is odd, and -2 when there are more than max_pairs pairs.
 */
static inline int fwp_pairs(const FwpEntry *e, uint64_t out[][2], size_t max_pairs)
{
    int pairs;

    if (!e || e->is_str || e->n == 0) {
        return 0;
    }
    if (e->n % 2) {
        return -1;
    }
    pairs = e->n / 2;
    if ((size_t)pairs > max_pairs) {
        return -2;
    }
    for (int i = 0; i < pairs; i++) {
        out[i][0] = e->v[2 * i];
        out[i][1] = e->v[2 * i + 1];
    }
    return pairs;
}

/*
 * A key that holds a list of integers (a single integer is a list of one).
 * Returns the number of integers stored in out, 0 when the entry is absent, is a string or is empty,
 * and -1 when the list has more than max integers.
 */
static inline int fwp_list(const FwpEntry *e, uint64_t *out, size_t max)
{
    if (!e || e->is_str || e->n == 0) {
        return 0;
    }
    if ((size_t)e->n > max) {
        return -1;
    }
    for (int i = 0; i < e->n; i++) {
        out[i] = e->v[i];
    }
    return e->n;
}

/*
 * A key that holds exactly one integer.  Returns 1 and stores it, 0 when the entry is absent, is a
 * string or is empty, and -1 when it is an array of more than one integer.
 */
static inline int fwp_u64(const FwpEntry *e, uint64_t *out)
{
    if (!e || e->is_str || e->n == 0) {
        return 0;
    }
    if (e->n != 1) {
        return -1;
    }
    *out = e->v[0];
    return 1;
}

#endif
