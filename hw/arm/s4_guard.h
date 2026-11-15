/* S5 (EMU-ONLY, host-only, off unless OURS_S4 is set): the guard logic of the boot snapshot, as a header with no QEMU include.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Why a header: like hw/arm/best1700_nor_fail.h it is libc only and `static inline`, so that
 * hw/arm/s4_snapshot.c and a standalone host test can compile the very same code.
 *
 * What it does
 *   - sha256 (FIPS 180-4), one implementation for the images, the RAM digest, the header hash and the key;
 *   - a KEY SET: a sorted list of (name, value) text pairs.  The key hash is the sha256 of the canonical bytes of every pair
 *     whose name does not start with "meta." (the meta pairs describe one particular save: save point, payload digests);
 *   - the .dev HEADER: magic, version, length, the whole key set (meta pairs included), sha256 of everything before it;
 *   - the key BUILDER from a context (QEMU version, icount mode, S3 switch states, table hash, sizeof list, argv, environ,
 *     image digests, RAM digests);
 *   - the COMPARER (names every mismatching key) and the PARSER (refuses a truncated, corrupt or malformed header, never crashes).
 *
 * Header layout (little endian):
 *   0   8  magic "S5DEVHDR"
 *   8   4  format version (S4G_HDR_VERSION)
 *   12  4  header length in bytes, including the trailing hash
 *   16  4  number of pairs
 *   20  4  reserved, 0
 *   24  .. pairs, sorted by name (strcmp), strictly ascending: u32 name length, u32 value length, name bytes, value bytes
 *   hl-32 32 sha256 of bytes [0, hl-32)
 * The device-state stream (QEMU's own savevm bytes) follows the header in the same file.
 *
 * Mutation hooks: -DS4G_MUT=<n> (test builds only) switches one piece of the logic off, so that a host test can
 * check that it fails without it.  S4G_MUT is undefined in the emulator.
 */
#ifndef S4_GUARD_H
#define S4_GUARD_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef S4G_MUT
#define S4G_MUT 0
#endif

#define S4G_FORMAT        "S5-1"
#define S4G_HDR_MAGIC     "S5DEVHDR"
#define S4G_HDR_VERSION   1u
#define S4G_MAX_KEYS      8192u
#define S4G_MAX_NAME      160u
#define S4G_MAX_VALUE     65536u
#define S4G_MAX_HEADER    (8u << 20)

/* ------------------------------------------------------------------ sha256 */

typedef struct S4Sha {
    uint32_t h[8];
    uint64_t n;                 /* bytes so far */
    uint8_t buf[64];
    size_t fill;
} S4Sha;

static const uint32_t s4g_k256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
};

#define S4G_ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static inline void s4g_sha_block(S4Sha *s, const uint8_t *p)
{
    uint32_t w[64], a, b, c, d, e, f, g, h;

    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)p[4 * i] << 24) | ((uint32_t)p[4 * i + 1] << 16) | ((uint32_t)p[4 * i + 2] << 8) | p[4 * i + 3];
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = S4G_ROR(w[i - 15], 7) ^ S4G_ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = S4G_ROR(w[i - 2], 17) ^ S4G_ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = s->h[0]; b = s->h[1]; c = s->h[2]; d = s->h[3]; e = s->h[4]; f = s->h[5]; g = s->h[6]; h = s->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = h + (S4G_ROR(e, 6) ^ S4G_ROR(e, 11) ^ S4G_ROR(e, 25)) + ((e & f) ^ (~e & g)) + s4g_k256[i] + w[i];
        uint32_t t2 = (S4G_ROR(a, 2) ^ S4G_ROR(a, 13) ^ S4G_ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d; s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}

static inline void s4g_sha_init(S4Sha *s)
{
    static const uint32_t iv[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };

    memcpy(s->h, iv, sizeof(iv));
    s->n = 0;
    s->fill = 0;
}

static inline void s4g_sha_update(S4Sha *s, const void *data, size_t len)
{
    const uint8_t *p = data;

    s->n += len;
    if (s->fill) {
        size_t take = 64 - s->fill < len ? 64 - s->fill : len;
        memcpy(s->buf + s->fill, p, take);
        s->fill += take;
        p += take;
        len -= take;
        if (s->fill == 64) {
            s4g_sha_block(s, s->buf);
            s->fill = 0;
        }
    }
    while (len >= 64) {
        s4g_sha_block(s, p);
        p += 64;
        len -= 64;
    }
    if (len) {
        memcpy(s->buf, p, len);
        s->fill = len;
    }
}

static inline void s4g_sha_final(S4Sha *s, uint8_t out[32])
{
    uint64_t bits = s->n * 8;
    uint8_t pad[72] = { 0x80 };
    size_t padlen = (s->fill < 56) ? 56 - s->fill : 120 - s->fill;
    uint8_t lenb[8];

    for (int i = 0; i < 8; i++) {
        lenb[i] = (uint8_t)(bits >> (56 - 8 * i));
    }
    s4g_sha_update(s, pad, padlen);
    s4g_sha_update(s, lenb, 8);
    for (int i = 0; i < 8; i++) {
        out[4 * i] = (uint8_t)(s->h[i] >> 24);
        out[4 * i + 1] = (uint8_t)(s->h[i] >> 16);
        out[4 * i + 2] = (uint8_t)(s->h[i] >> 8);
        out[4 * i + 3] = (uint8_t)s->h[i];
    }
}

static inline void s4g_hex(const uint8_t *d, size_t n, char *out)   /* out: 2n+1 bytes */
{
    static const char hx[] = "0123456789abcdef";

    for (size_t i = 0; i < n; i++) {
        out[2 * i] = hx[d[i] >> 4];
        out[2 * i + 1] = hx[d[i] & 15];
    }
    out[2 * n] = 0;
}

static inline void s4g_sha_hex(const void *data, size_t len, char hex[65])
{
    S4Sha s;
    uint8_t d[32];

    s4g_sha_init(&s);
    s4g_sha_update(&s, data, len);
    s4g_sha_final(&s, d);
    s4g_hex(d, 32, hex);
}

/* ------------------------------------------------------------------ key set */

typedef struct S4Kv {
    char *name;
    char *value;
} S4Kv;

typedef struct S4Key {
    S4Kv *kv;
    size_t n, cap;
} S4Key;

static inline void *s4g_xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);

    if (!p) {
        fprintf(stderr, "s4: out of memory\n");
        abort();
    }
    return p;
}

static inline char *s4g_xstrdup(const char *s)
{
    size_t n = strlen(s);
    char *p = s4g_xmalloc(n + 1);

    memcpy(p, s, n + 1);
    return p;
}

static inline char *s4g_xstrndup(const char *s, size_t n)
{
    char *p = s4g_xmalloc(n + 1);

    memcpy(p, s, n);
    p[n] = 0;
    return p;
}

static inline void s4g_err(char *err, size_t en, const char *fmt, const char *a, unsigned long long b)
{
    if (err && en) {
        snprintf(err, en, fmt, a ? a : "", b);
    }
}

static inline void s4k_init(S4Key *k)
{
    k->kv = NULL;
    k->n = k->cap = 0;
}

static inline void s4k_free(S4Key *k)
{
    for (size_t i = 0; i < k->n; i++) {
        free(k->kv[i].name);
        free(k->kv[i].value);
    }
    free(k->kv);
    s4k_init(k);
}

static inline const char *s4k_get(const S4Key *k, const char *name)
{
    for (size_t i = 0; i < k->n; i++) {
        if (!strcmp(k->kv[i].name, name)) {
            return k->kv[i].value;
        }
    }
    return NULL;
}

static inline bool s4g_name_ok(const char *name)
{
    size_t n = strlen(name);

    if (n < 1 || n > S4G_MAX_NAME) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c < 0x21 || c > 0x7e || c == '=') {
            return false;
        }
    }
    return true;
}

/* Add one pair.  Refuses an invalid name, an over-long value and a duplicate name. */
static inline bool s4k_add(S4Key *k, const char *name, const char *value, char *err, size_t en)
{
    if (!s4g_name_ok(name)) {
        s4g_err(err, en, "key name '%s' is empty, too long or has a character outside 0x21..0x7e or '='%.0llu", name, 0);
        return false;
    }
    if (strlen(value) > S4G_MAX_VALUE) {
        s4g_err(err, en, "value of key '%s' is longer than the limit%.0llu", name, 0);
        return false;
    }
    if (k->n >= S4G_MAX_KEYS) {
        s4g_err(err, en, "more than %.0s%llu keys", "", S4G_MAX_KEYS);
        return false;
    }
    if (s4k_get(k, name)) {
        s4g_err(err, en, "duplicate key '%s'%.0llu", name, 0);
        return false;
    }
    if (k->n == k->cap) {
        size_t nc = k->cap ? k->cap * 2 : 64;
        S4Kv *nv = s4g_xmalloc(nc * sizeof(S4Kv));

        if (k->n) {
            memcpy(nv, k->kv, k->n * sizeof(S4Kv));
        }
        free(k->kv);
        k->kv = nv;
        k->cap = nc;
    }
    k->kv[k->n].name = s4g_xstrdup(name);
    k->kv[k->n].value = s4g_xstrdup(value);
    k->n++;
    return true;
}

static inline bool s4k_addf(S4Key *k, char *err, size_t en, const char *name, const char *fmt, ...) __attribute__((format(printf, 5, 6)));
#include <stdarg.h>
static inline bool s4k_addf(S4Key *k, char *err, size_t en, const char *name, const char *fmt, ...)
{
    char buf[S4G_MAX_VALUE + 1];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    return s4k_add(k, name, buf, err, en);
}

static inline int s4g_kv_cmp(const void *a, const void *b)
{
    return strcmp(((const S4Kv *)a)->name, ((const S4Kv *)b)->name);
}

static inline void s4k_sort(S4Key *k)
{
    if (k->n > 1) {
        qsort(k->kv, k->n, sizeof(S4Kv), s4g_kv_cmp);
    }
}

static inline bool s4g_is_meta(const char *name)
{
    return !strncmp(name, "meta.", 5);
}

static inline void s4g_put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static inline uint32_t s4g_get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* The key hash: sha256 over u32 name length, u32 value length, name, value of every pair in name order, "meta." pairs left out. */
static inline void s4k_hash(const S4Key *k, uint8_t out[32])
{
    S4Sha s;
    uint8_t l[8];

    s4g_sha_init(&s);
    for (size_t i = 0; i < k->n; i++) {
        size_t nl = strlen(k->kv[i].name), vl = strlen(k->kv[i].value);
#if S4G_MUT == 1   /* the hash ignores values */
        vl = 0;
#endif
        if (s4g_is_meta(k->kv[i].name)) {
            continue;
        }
        s4g_put32(l, (uint32_t)nl);
        s4g_put32(l + 4, (uint32_t)vl);
        s4g_sha_update(&s, l, 8);
        s4g_sha_update(&s, k->kv[i].name, nl);
        s4g_sha_update(&s, k->kv[i].value, vl);
    }
    s4g_sha_final(&s, out);
}

static inline void s4k_hash_hex(const S4Key *k, char hex[65])
{
    uint8_t d[32];

    s4k_hash(k, d);
    s4g_hex(d, 32, hex);
}

/* ------------------------------------------------------------------ the .dev header */

/* Build the header bytes for a sorted key set (meta pairs included).  Caller frees *out. */
static inline bool s4h_build(const S4Key *k, uint8_t **out, size_t *outn, char *err, size_t en)
{
    size_t len = 24 + 32;
    uint8_t *b, *p;
    S4Sha s;

    for (size_t i = 0; i < k->n; i++) {
        len += 8 + strlen(k->kv[i].name) + strlen(k->kv[i].value);
        if (i && strcmp(k->kv[i - 1].name, k->kv[i].name) >= 0) {
            s4g_err(err, en, "key set is not sorted at '%s'%.0llu", k->kv[i].name, 0);
            return false;
        }
    }
    if (len > S4G_MAX_HEADER) {
        s4g_err(err, en, "header would be larger than %.0s%llu bytes", "", S4G_MAX_HEADER);
        return false;
    }
    b = s4g_xmalloc(len);
    memcpy(b, S4G_HDR_MAGIC, 8);
    s4g_put32(b + 8, S4G_HDR_VERSION);
    s4g_put32(b + 12, (uint32_t)len);
    s4g_put32(b + 16, (uint32_t)k->n);
    s4g_put32(b + 20, 0);
    p = b + 24;
    for (size_t i = 0; i < k->n; i++) {
        size_t nl = strlen(k->kv[i].name), vl = strlen(k->kv[i].value);

        s4g_put32(p, (uint32_t)nl);
        s4g_put32(p + 4, (uint32_t)vl);
        memcpy(p + 8, k->kv[i].name, nl);
        memcpy(p + 8 + nl, k->kv[i].value, vl);
        p += 8 + nl + vl;
    }
    s4g_sha_init(&s);
    s4g_sha_update(&s, b, len - 32);
    s4g_sha_final(&s, b + len - 32);
    *out = b;
    *outn = len;
    return true;
}

/* Parse and validate a header from `avail` readable bytes.  Refuses (false + message, `out` left empty) a short, corrupt, mis-hashed or
 * malformed header.  Every read is bounds-checked: any byte string is safe to pass.  On success *hdr_len is the header length. */
static inline bool s4h_parse(const uint8_t *b, size_t avail, S4Key *out, size_t *hdr_len, char *err, size_t en)
{
    uint32_t hl, nk;
    size_t pos;
    S4Sha s;
    uint8_t d[32];

    s4k_init(out);
    if (avail < 24 + 32) {
        s4g_err(err, en, "truncated header: only %.0s%llu bytes", "", (unsigned long long)avail);
        return false;
    }
    if (memcmp(b, S4G_HDR_MAGIC, 8) != 0) {
        s4g_err(err, en, "bad magic (not an S5 snapshot header)%.0s%.0llu", "", 0);
        return false;
    }
    if (s4g_get32(b + 8) != S4G_HDR_VERSION) {
        s4g_err(err, en, "unsupported header format version %.0s%llu", "", (unsigned long long)s4g_get32(b + 8));
        return false;
    }
    hl = s4g_get32(b + 12);
    nk = s4g_get32(b + 16);
    if (hl < 24 + 32 || hl > S4G_MAX_HEADER) {
        s4g_err(err, en, "bad header length %.0s%llu", "", (unsigned long long)hl);
        return false;
    }
    if ((size_t)hl > avail) {
        s4g_err(err, en, "truncated header: it says %.0s%llu bytes", "", (unsigned long long)hl);
        return false;
    }
    if (nk > S4G_MAX_KEYS || s4g_get32(b + 20) != 0) {
        s4g_err(err, en, "bad key count or reserved field (%.0s%llu keys)", "", (unsigned long long)nk);
        return false;
    }
#if S4G_MUT != 2   /* the header hash is not checked */
    s4g_sha_init(&s);
    s4g_sha_update(&s, b, hl - 32);
    s4g_sha_final(&s, d);
    if (memcmp(d, b + hl - 32, 32) != 0) {
        s4g_err(err, en, "header hash mismatch (corrupt header)%.0s%.0llu", "", 0);
        return false;
    }
#else
    (void)s; (void)d;
#endif
    pos = 24;
    for (uint32_t i = 0; i < nk; i++) {
        uint32_t nl, vl;
        char *name, *value;
        char e2[256];

        if ((size_t)hl - 32 - pos < 8) {
            s4g_err(err, en, "pair %.0s%llu runs past the header", "", (unsigned long long)i);
            goto bad;
        }
        nl = s4g_get32(b + pos);
        vl = s4g_get32(b + pos + 4);
        pos += 8;
        if (nl < 1 || nl > S4G_MAX_NAME || vl > S4G_MAX_VALUE || (size_t)nl + vl > (size_t)hl - 32 - pos) {
            s4g_err(err, en, "pair %.0s%llu has a bad length", "", (unsigned long long)i);
            goto bad;
        }
        name = s4g_xstrndup((const char *)b + pos, nl);
        value = s4g_xstrndup((const char *)b + pos + nl, vl);
        pos += (size_t)nl + vl;
        if (strlen(name) != nl || strlen(value) != vl) {
            s4g_err(err, en, "pair %.0s%llu contains a NUL byte", "", (unsigned long long)i);
            free(name);
            free(value);
            goto bad;
        }
        if (i && strcmp(out->kv[out->n - 1].name, name) >= 0) {
            s4g_err(err, en, "pairs are not sorted or a name is repeated at %.0s%llu", "", (unsigned long long)i);
            free(name);
            free(value);
            goto bad;
        }
        if (!s4k_add(out, name, value, e2, sizeof(e2))) {
            s4g_err(err, en, "pair %.0s%llu: invalid", "", (unsigned long long)i);
            free(name);
            free(value);
            goto bad;
        }
        free(name);
        free(value);
    }
    if (pos != (size_t)hl - 32) {
        s4g_err(err, en, "%.0s%llu stray bytes between the pairs and the hash", "", (unsigned long long)((size_t)hl - 32 - pos));
        goto bad;
    }
    *hdr_len = hl;
    return true;
bad:
    s4k_free(out);
    return false;
}

/* Compare the key of a saved snapshot with the key of this process: every non-"meta." name of either side that is absent on the other
 * or has another value is one mismatch, one line in `msg` ("  key NAME: saved=... now=...").  Returns the number of mismatches. */
static inline void s4g_show(char *dst, size_t n, const char *v)
{
    if (!v) {
        snprintf(dst, n, "(absent)");
    } else if (strlen(v) > 96) {
        snprintf(dst, n, "%.80s...(%zu bytes)", v, strlen(v));
    } else {
        snprintf(dst, n, "%s", v);
    }
}

static inline unsigned s4k_compare(const S4Key *saved, const S4Key *mine, char *msg, size_t mn)
{
    unsigned bad = 0;
    size_t used = 0;
    char a[128], b[128], line[512];

    if (msg && mn) {
        msg[0] = 0;
    }
    for (int pass = 0; pass < 2; pass++) {
        const S4Key *x = pass ? mine : saved, *y = pass ? saved : mine;

        for (size_t i = 0; i < x->n; i++) {
            const char *name = x->kv[i].name, *v = x->kv[i].value, *w;

            if (s4g_is_meta(name)) {
                continue;
            }
            w = s4k_get(y, name);
            if (pass == 1 && w) {
                continue;    /* both present: handled in pass 0 */
            }
            if (w && !strcmp(v, w)) {
                continue;
            }
            s4g_show(a, sizeof(a), pass ? w : v);
            s4g_show(b, sizeof(b), pass ? v : w);
            bad++;
            snprintf(line, sizeof(line), "  key %s: saved=%s now=%s\n", name, a, b);
            if (msg && used + strlen(line) < mn) {
                memcpy(msg + used, line, strlen(line) + 1);
                used += strlen(line);
            }
        }
    }
    return bad;
}

/* ------------------------------------------------------------------ the key builder */

/* Environment variables: which ones belong to the key, and how a path value is normalised.  Every variable whose name starts with OURS_ or
 * MIBAND_ is part of the key (a superset of the ones the emulator reads, which makes a missed name harmless), except the S4 switches
 * themselves (OURS_S4_*).  Value classes (from a scan of the sources):
 *   IN   the value is a file the emulator reads: the key carries "<in>" and the file's sha256 goes in as img.<NAME>
 *   OUT  the value is a path the emulator writes (run tag in the name): the key carries "<out>"
 *   AP   OURS_AP_SAVE: "<hexaddr>:<hexlen>@<virtual ms>=<file name>,...": the file names become "<out>", the rest is kept
 *   VAL  everything else: the value verbatim */
enum { S4G_ENV_VAL = 0, S4G_ENV_IN, S4G_ENV_OUT, S4G_ENV_AP };

static const char *const s4g_env_in[] = { "OURS_NAND_IMAGE", NULL };
static const char *const s4g_env_out[] = {
    "OURS_AIR_LOG", "OURS_AIR_APP_RAWLOG", "OURS_LCDC_OUT", "OURS_LCDC_TRACE", "MIBAND_DISPLAY_TIMING_FILE", "MIBAND_GPU_TIMING_FILE",
    "MIBAND_DISPLAY_DUMP_DIR", "MIBAND_AGGRESSIVE_DUMP_DIR", "OURS_GPU_FADE_DIR", "OURS_GPU_STREAM_DIR", "MIBAND_NET_TRACE",
    "MIBAND_HCI_TRACE", NULL
};

static inline bool s4g_in_list(const char *const *l, const char *s)
{
    for (; *l; l++) {
        if (!strcmp(*l, s)) {
            return true;
        }
    }
    return false;
}

static inline bool s4g_env_is_key(const char *name)
{
    if (!strcmp(name, "OURS_S4") || strncmp(name, "OURS_S4_", 8) == 0) {
        return false;
    }
    /* (H73): the input socket variables (OURS_INPUT_SOCK, _LOG, _REPLAY, _TICK_MS, _TAP_MS, _LONG_MS, _KNOB_STEP) are host-side state and are not
     * key members by name; the one setting that is guest-visible, the tick carrier's tick (OBS: an armed tick timer changes the guest's timing
     * with no command at all), enters the key as the derived pair input.tick (s4_snapshot.c, ours_input_tick_key), so a snapshot
     * saved with a tick loads only with the same tick, and one saved without a tick refuses a tick run and the other way round. The hook carrier
     * (the default) adds no deadline: a run with the socket armed is the same guest run as one without it (OBS), so its
     * snapshots need no key and a snapshot saved without the socket loads with it. Commands change the guest only through the device models,
     * whose state the snapshot carries. */
    if (strncmp(name, "OURS_INPUT_", 11) == 0) {
        return false;
    }
    return !strncmp(name, "OURS_", 5) || !strncmp(name, "MIBAND_", 7);
}

/* S5 D2 (fail-open): an OURS_S4_* switch (LOAD, SAVE_AT, STOP_AT, ...) in the environment while OURS_S4 itself is unset, "0" or empty would be
 * ignored and the run would boot in full from reset although the caller asked for a snapshot.  Returns the first such variable's name
 * (a pointer into envp[i], valid up to the '=') or NULL; length of the name goes to *len. */
static inline const char *s4g_orphan_switch(char **envp, size_t *len)
{
    for (; envp && *envp; envp++) {
        if (!strncmp(*envp, "OURS_S4_", 8)) {
            const char *eq = strchr(*envp, '=');

            *len = eq ? (size_t)(eq - *envp) : strlen(*envp);
            return *envp;
        }
    }
    return NULL;
}

static inline int s4g_env_class(const char *name)
{
#if S4G_MUT == 3   /* IN variables are not classified: the raw path (which holds a run tag) goes into the key */
    (void)name;
    return S4G_ENV_VAL;
#else
    if (s4g_in_list(s4g_env_in, name)) {
        return S4G_ENV_IN;
    }
    if (s4g_in_list(s4g_env_out, name)) {
        return S4G_ENV_OUT;
    }
    if (!strcmp(name, "OURS_AP_SAVE")) {
        return S4G_ENV_AP;
    }
    return S4G_ENV_VAL;
#endif
}

/* "a:b@c=file.bin,d:e@f=other.bin" -> "a:b@c=<out>,d:e@f=<out>" (the text after the last '=' of every comma token) */
static inline char *s4g_norm_ap_save(const char *v)
{
    size_t n = strlen(v);
    char *o = s4g_xmalloc(n + 8 * (n / 2 + 2) + 1), *w = o;
    const char *t = v;

    for (;;) {
        const char *e = strchr(t, ','), *end = e ? e : t + strlen(t), *eq = NULL;

        for (const char *q = t; q < end; q++) {
            if (*q == '=') {
                eq = q;
            }
        }
        if (eq) {
            memcpy(w, t, (size_t)(eq - t) + 1);
            w += (eq - t) + 1;
            memcpy(w, "<out>", 5);
            w += 5;
        } else {
            memcpy(w, t, (size_t)(end - t));
            w += end - t;
        }
        if (!e) {
            break;
        }
        *w++ = ',';
        t = e + 1;
    }
    *w = 0;
    return o;
}

/* A list of file inputs found in argv / environ: role = the name the image gets in the key (img.<role>), path = the file to hash. */
typedef struct S4Input {
    char *role;
    char *path;
    bool hook_only;     /* the path is "-" (standard input): only the load-site hook can hash it */
} S4Input;

typedef struct S4Inputs {
    S4Input *v;
    size_t n, cap;
} S4Inputs;

static inline void s4i_add(S4Inputs *l, const char *role, const char *path, bool hook_only)
{
    if (l->n == l->cap) {
        size_t nc = l->cap ? l->cap * 2 : 16;
        S4Input *nv = s4g_xmalloc(nc * sizeof(S4Input));

        if (l->n) {
            memcpy(nv, l->v, l->n * sizeof(S4Input));
        }
        free(l->v);
        l->v = nv;
        l->cap = nc;
    }
    l->v[l->n].role = s4g_xstrdup(role);
    l->v[l->n].path = s4g_xstrdup(path);
    l->v[l->n].hook_only = hook_only;
    l->n++;
}

static inline void s4i_free(S4Inputs *l)
{
    for (size_t i = 0; i < l->n; i++) {
        free(l->v[i].role);
        free(l->v[i].path);
    }
    free(l->v);
    l->v = NULL;
    l->n = l->cap = 0;
}

/* Machine properties whose value is a file path, and the ones this snapshot does not support at all. */
static const char *const s4g_prop_in[] = {
    "tee-image", "cp-image", "bth-image", "bth-nor-state", "audio-image", "audio-endpoint-profile", "hardware-config", NULL
};
static const char *const s4g_prop_refuse[] = { "emmc-drive", "netdev", NULL };

/* The options of the command line that this snapshot does not support: they add block devices, network or a second state source whose
 * contents are not enumerated.  "-nic none" is allowed. */
static const char *const s4g_opt_refuse[] = {
    "-drive", "-blockdev", "-hda", "-hdb", "-hdc", "-hdd", "-cdrom", "-fda", "-fdb", "-sd", "-mtdblock", "-pflash", "-incoming", "-loadvm",
    "-snapshot", "-netdev", "-usbdevice", "-initrd", "-dtb", "-bios", NULL
};

static inline const char *s4g_list_find(const char *const *l, const char *s)
{
    for (; *l; l++) {
        if (!strcmp(*l, s)) {
            return *l;
        }
    }
    return NULL;
}

/* Normalise the value of -machine: "type,k=v,..." (",," is a literal comma): path-valued properties become "k=<in>" and are listed in `in`
 * (the value "-" is standard input: kept, listed as hook_only); refused properties set *refuse. */
static inline char *s4g_norm_machine(const char *v, S4Inputs *in, const char **refuse)
{
    size_t n = strlen(v);
    char *o = s4g_xmalloc(n + 16 * (n / 2 + 2) + 1), *w = o;
    const char *t = v;

    for (;;) {
        const char *e = t;
        const char *eq;
        char key[64] = "";
        bool done = false;

        while (*e && !(*e == ',' && e[1] != ',')) {
            e += (*e == ',') ? 2 : 1;       /* ",," stays inside the token */
        }
        eq = memchr(t, '=', (size_t)(e - t));
        if (eq && (size_t)(eq - t) < sizeof(key)) {
            memcpy(key, t, (size_t)(eq - t));
            key[eq - t] = 0;
        }
        if (key[0]) {
            const char *bad = s4g_list_find(s4g_prop_refuse, key);

            if (bad && refuse && !*refuse) {
                *refuse = bad;
            }
            if (s4g_list_find(s4g_prop_in, key) && eq + 1 < e) {
                char *path = s4g_xstrndup(eq + 1, (size_t)(e - eq - 1));
                bool stdin_ = !strcmp(path, "-");

                s4i_add(in, key, path, stdin_);
                memcpy(w, t, (size_t)(eq - t) + 1);
                w += (eq - t) + 1;
                if (stdin_) {
                    *w++ = '-';
                } else {
                    memcpy(w, "<in>", 4);
                    w += 4;
                }
                free(path);
                done = true;
            }
        }
        if (!done) {
            memcpy(w, t, (size_t)(e - t));
            w += e - t;
        }
        if (!*e) {
            break;
        }
        *w++ = ',';
        t = e + 1;
    }
    *w = 0;
    return o;
}

/* "file:/x/y.serial" -> "file:<out>"; "unix:/x/q.sock,server=on" -> "unix:<out>,server=on"; other forms unchanged. */
static inline char *s4g_norm_chardev(const char *v)
{
    static const char *const pre[] = { "file:", "unix:", "pipe:", NULL };

    for (int i = 0; pre[i]; i++) {
        size_t pl = strlen(pre[i]);

        if (!strncmp(v, pre[i], pl)) {
            const char *rest = strchr(v + pl, ',');
            size_t tl = rest ? strlen(rest) : 0;
            char *o = s4g_xmalloc(pl + 5 + tl + 1);

            memcpy(o, v, pl);
            memcpy(o + pl, "<out>", 5);
            if (tl) {
                memcpy(o + pl + 5, rest, tl);
            }
            o[pl + 5 + tl] = 0;
            return o;
        }
    }
    return s4g_xstrdup(v);
}

/* argv -> keys argv.NNNN (index of the argument, argv[0] left out).  Normalised: -D and -pidfile paths ("<out>"), -serial/-monitor/-qmp
 * file:/unix:/pipe: paths ("<out>"), -kernel ("<in>", listed as role "kernel"), path-valued -machine properties.  *refuse gets a text when
 * the command line holds an unsupported option or property. */
static inline bool s4g_argv_keys(S4Key *k, S4Inputs *in, int argc, char **argv, const char **refuse, char *err, size_t en)
{
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        char name[32], *norm = NULL;
        bool is_opt_value = false;
        const char *prev = i > 1 ? argv[i - 1] : "";

        if (!a) {
            s4g_err(err, en, "argv[%.0s%llu] is NULL", "", (unsigned long long)i);
            return false;
        }
        if (a[0] == '-' && refuse && !*refuse) {
            *refuse = s4g_list_find(s4g_opt_refuse, a);
        }
        if (!strcmp(a, "-nic") && i + 1 < argc && strcmp(argv[i + 1], "none") != 0 && refuse && !*refuse) {
            *refuse = "-nic (other than none)";
        }
        if (prev[0] == '-' && a[0] != '-') {
            is_opt_value = true;
        } else if (prev[0] == '-' && a[0] == '-' && a[1] >= '0' && a[1] <= '9') {
            is_opt_value = true;
        }
        if (is_opt_value && (!strcmp(prev, "-D") || !strcmp(prev, "-pidfile"))) {
            norm = s4g_xstrdup("<out>");
        } else if (is_opt_value && (!strcmp(prev, "-serial") || !strcmp(prev, "-monitor") || !strcmp(prev, "-qmp") ||
                                    !strcmp(prev, "-qmp-pretty") || !strcmp(prev, "-chardev"))) {
            norm = s4g_norm_chardev(a);
        } else if (is_opt_value && !strcmp(prev, "-kernel")) {
            s4i_add(in, "kernel", a, false);
            norm = s4g_xstrdup("<in>");
        } else if (is_opt_value && (!strcmp(prev, "-machine") || !strcmp(prev, "-M"))) {
            norm = s4g_norm_machine(a, in, refuse);
        } else {
            norm = s4g_xstrdup(a);
        }
        snprintf(name, sizeof(name), "argv.%04d", i);
        {
            bool ok = s4k_add(k, name, norm, err, en);

            free(norm);
            if (!ok) {
                return false;
            }
        }
    }
    return true;
}

static inline bool s4g_env_keys(S4Key *k, S4Inputs *in, char **envp, char *err, size_t en)
{
    for (char **e = envp; e && *e; e++) {
        const char *eq = strchr(*e, '=');
        char *nm, name[S4G_MAX_NAME + 8];
        const char *v;
        char *norm = NULL;
        bool ok;

        if (!eq || eq == *e) {
            continue;
        }
        nm = s4g_xstrndup(*e, (size_t)(eq - *e));
        if (!s4g_env_is_key(nm)) {
            free(nm);
            continue;
        }
        v = eq + 1;
        snprintf(name, sizeof(name), "env.%.*s", (int)S4G_MAX_NAME, nm);
        if (s4k_get(k, name)) {          /* a repeated name: getenv() answers the first, so do the keys */
            free(nm);
            continue;
        }
        switch (s4g_env_class(nm)) {
        case S4G_ENV_IN:
            if (*v) {
                s4i_add(in, nm, v, false);
                norm = s4g_xstrdup("<in>");
            } else {
                norm = s4g_xstrdup("");
            }
            break;
        case S4G_ENV_OUT:
            norm = s4g_xstrdup(*v ? "<out>" : "");
            break;
        case S4G_ENV_AP:
            norm = s4g_norm_ap_save(v);
            break;
        default:
            norm = s4g_xstrdup(v);
        }
        ok = s4k_add(k, name, norm, err, en);
        free(norm);
        free(nm);
        if (!ok) {
            return false;
        }
    }
    return true;
}

typedef struct S4SizeRecG { const char *name; unsigned size; } S4SizeRecG;
typedef struct S4Digest { const char *name; const char *value; } S4Digest;    /* name: key suffix; value: "<hex> <bytes>" or similar */

typedef struct S4Ctx {
    const char *qemu_version;
    const char *icount_mode;
    int s3_notify, s3_jit, s3_envcache;
    const char *table_sha256;
    const S4SizeRecG *sizes;
    size_t nsizes;
    int argc;
    char **argv;
    char **envp;
    const S4Digest *imgs;  size_t nimgs;     /* key img.<name> */
    const S4Digest *ram;   size_t nram;      /* key ram.init.<name> */
} S4Ctx;

/* Collect the file inputs the key will name (so that the caller can hash them), then build the key.  Two calls, same context. */
static inline bool s4g_collect_inputs(const S4Ctx *c, S4Inputs *in, const char **refuse, char *err, size_t en)
{
    S4Key tmp;
    bool ok;

    s4k_init(&tmp);
    ok = s4g_argv_keys(&tmp, in, c->argc, c->argv, refuse, err, en) && s4g_env_keys(&tmp, in, c->envp, err, en);
    s4k_free(&tmp);
    return ok;
}

static inline bool s4g_build_key(const S4Ctx *c, S4Key *k, char *err, size_t en)
{
    S4Inputs in = { 0 };
    const char *refuse = NULL;
    bool ok = true;

    s4k_init(k);
    ok = ok && s4k_add(k, "fmt.version", S4G_FORMAT, err, en);
#if S4G_MUT != 4
    ok = ok && s4k_add(k, "qemu.version", c->qemu_version, err, en);
#endif
#if S4G_MUT != 5
    ok = ok && s4k_add(k, "icount.mode", c->icount_mode, err, en);
#endif
#if S4G_MUT != 6
    ok = ok && s4k_addf(k, err, en, "s3.no_icount_notify", "%d", c->s3_notify);
    ok = ok && s4k_addf(k, err, en, "s3.jit_elide", "%d", c->s3_jit);
    ok = ok && s4k_addf(k, err, en, "s3.envcache", "%d", c->s3_envcache);
#endif
#if S4G_MUT != 7
    ok = ok && s4k_add(k, "table.input_sha256", c->table_sha256, err, en);
    for (size_t i = 0; ok && i < c->nsizes; i++) {
        char nm[S4G_MAX_NAME + 1];

        snprintf(nm, sizeof(nm), "sizeof.%s", c->sizes[i].name);
        ok = s4k_addf(k, err, en, nm, "%u", c->sizes[i].size);
    }
#endif
#if S4G_MUT != 8
    ok = ok && s4g_argv_keys(k, &in, c->argc, c->argv, &refuse, err, en);
#endif
#if S4G_MUT != 9
    ok = ok && s4g_env_keys(k, &in, c->envp, err, en);
#endif
#if S4G_MUT != 10
    for (size_t i = 0; ok && i < c->nimgs; i++) {
        char nm[S4G_MAX_NAME + 1];

        snprintf(nm, sizeof(nm), "img.%s", c->imgs[i].name);
        ok = s4k_add(k, nm, c->imgs[i].value, err, en);
    }
#endif
#if S4G_MUT != 11
    for (size_t i = 0; ok && i < c->nram; i++) {
        char nm[S4G_MAX_NAME + 1];

        snprintf(nm, sizeof(nm), "ram.init.%s", c->ram[i].name);
        ok = s4k_add(k, nm, c->ram[i].value, err, en);
    }
#endif
    (void)refuse;       /* only the argv keys fill it; the caller checks it through s4g_collect_inputs() */
    s4i_free(&in);
    if (ok) {
        s4k_sort(k);
    } else {
        s4k_free(k);
    }
    return ok;
}

#endif /* S4_GUARD_H */
