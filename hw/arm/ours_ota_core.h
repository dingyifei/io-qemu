/* SPDX-License-Identifier: GPL-2.0-or-later */
/* ours-ota-core: the virtual phone's firmware sender (HARNESS H111, H113). Pure C, no QEMU dependency, so host tests include it.
 *
 * The phone side of the firmware update business (business 0x09) of the vendor's application protocol, as we observed it for
 * interoperability (the same protocol as the virtual central in ours_btc_air.c):
 *   frame      AA 55, BE16 L, BE16 message number, type, business, payload, BE16 CRC-16/XMODEM over the bytes from offset 4
 *   envelope   protobuf: 1 version (varint, 1), 2 type (varint), 3 message (JSON text), 4 data (bytes), 5 sequence, 6 mode
 *   sequence   phone queries 1 (installed OS), 3 {OtaSize}, 4 {Mode}; then the glasses pull: 5 -> {OtaVersion}, 6 -> the manifest
 *              text, 7 {Name,Start,Size} -> the same three keys plus Size bytes of the file in field 4; 8 progress, 9 install
 *              phase begins, 10 {errcode} come from the glasses unasked
 * No vendor code or bytes: every encoder and parser below is our own, written from that description. The sender never invents a
 * file: a slice is served only from the package folder, only for a name in the manifest it sent, and only inside the file. */
#ifndef OURS_OTA_CORE_H
#define OURS_OTA_CORE_H
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <inttypes.h>

#define OTA_BUSINESS 0x09
#define OTA_SLICE_MAX 51200u            /* the largest slice the sender serves per request (model limit); a larger request is refused */
#define OTA_FRAME_MAX 65535u
#define OTA_NAME_MAX 128
#define OTA_FILES_MAX 64

static inline uint16_t ota_crc16(const uint8_t *d, unsigned n)
{
    uint16_t c = 0;
    for (unsigned i = 0; i < n; i++) {
        c ^= (uint16_t)d[i] << 8;
        for (unsigned k = 0; k < 8; k++) { c = (c & 0x8000) ? (uint16_t)((c << 1) ^ 0x1021) : (uint16_t)(c << 1); }
    }
    return c;
}

/* An ordinary frame, no optional header: AA 55 L(BE16) msgno(BE16) type business payload CRC(BE16). Returns its length or 0. */
static inline unsigned ota_frame(uint8_t *o, unsigned cap, uint16_t msgno, uint8_t type, uint8_t business, const uint8_t *pl, unsigned n)
{
    unsigned L = 4 + n; uint16_t crc;
    if (type & 0x86 || L > 0xffffu || 6 + L > cap) { return 0; }   /* only the plain form: no address, no slice header, no shift */
    o[0] = 0xaa; o[1] = 0x55; o[2] = (uint8_t)(L >> 8); o[3] = (uint8_t)L; o[4] = (uint8_t)(msgno >> 8); o[5] = (uint8_t)msgno;
    o[6] = type; o[7] = business;
    if (n) { memmove(o + 8, pl, n); }
    crc = ota_crc16(o + 4, L); o[4 + L] = (uint8_t)(crc >> 8); o[5 + L] = (uint8_t)crc;
    return 6 + L;
}

static inline unsigned ota_varint(uint8_t *o, uint64_t v)
{
    unsigned n = 0;
    while (v > 127) { o[n++] = (uint8_t)(v | 128); v >>= 7; }
    o[n++] = (uint8_t)v;
    return n;
}

/* The envelope: 08 01 10 <type> [1a <len> json] [22 <len> data]. Empty JSON and empty data are left out (control paths). */
static inline unsigned ota_pb_build(uint8_t *o, unsigned cap, unsigned type, const char *json, unsigned jl, const uint8_t *data, unsigned dl)
{
    unsigned n = 0;
    if (cap < 24 + (uint64_t)jl + dl || type > 127) { return 0; }
    o[n++] = 0x08; o[n++] = 0x01; o[n++] = 0x10; o[n++] = (uint8_t)type;
    if (jl) { o[n++] = 0x1a; n += ota_varint(o + n, jl); memcpy(o + n, json, jl); n += jl; }
    if (dl) { o[n++] = 0x22; n += ota_varint(o + n, dl); memcpy(o + n, data, dl); n += dl; }
    return n;
}

typedef struct {
    bool have_type, have_msg, have_data;
    uint64_t version, type, seq, mode;
    const uint8_t *msg; unsigned msg_len;
    const uint8_t *data; unsigned data_len;
} OtaPb;

static inline int ota_get_varint(const uint8_t *p, unsigned n, unsigned *at, uint64_t *v)
{
    uint64_t x = 0; unsigned s = 0;
    while (*at < n) {
        uint8_t b = p[(*at)++];
        if (s > 63) { return -1; }
        x |= (uint64_t)(b & 0x7f) << s; s += 7;
        if (!(b & 0x80)) { *v = x; return 0; }
    }
    return -1;
}

/* Parses the envelope; unknown fields of wire types 0, 1, 2, 5 are skipped. 0 on success, negative on malformed input. */
static inline int ota_pb_parse(const uint8_t *p, unsigned n, OtaPb *o)
{
    unsigned at = 0;
    memset(o, 0, sizeof(*o));
    while (at < n) {
        uint64_t key, v; unsigned f, wt;
        if (ota_get_varint(p, n, &at, &key)) { return -1; }
        f = (unsigned)(key >> 3); wt = (unsigned)(key & 7);
        if (wt == 0) {
            if (ota_get_varint(p, n, &at, &v)) { return -2; }
            if (f == 1) { o->version = v; } else if (f == 2) { o->type = v; o->have_type = true; } else if (f == 5) { o->seq = v; } else if (f == 6) { o->mode = v; }
        } else if (wt == 2) {
            if (ota_get_varint(p, n, &at, &v) || v > n - at) { return -3; }
            if (f == 3) { o->msg = p + at; o->msg_len = (unsigned)v; o->have_msg = true; }
            if (f == 4) { o->data = p + at; o->data_len = (unsigned)v; o->have_data = true; }
            at += (unsigned)v;
        } else if (wt == 1) {
            if (n - at < 8) { return -4; }
            at += 8;
        } else if (wt == 5) {
            if (n - at < 4) { return -4; }
            at += 4;
        } else {
            return -5;
        }
    }
    return o->have_type ? 0 : -6;
}

/* ---- a small JSON reader for top-level keys of a flat object (what the glasses send on this business) ---- */
static inline const char *ota_json_skip_ws(const char *p, const char *e) { while (p < e && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) { p++; } return p; }
/* skips one JSON value (string, number, literal, nested object or array); NULL on malformed input */
static inline const char *ota_json_skip_value(const char *p, const char *e, int depth)
{
    p = ota_json_skip_ws(p, e);
    if (p >= e || depth > 16) { return NULL; }
    if (*p == '"') {
        for (p++; p < e; p++) { if (*p == '\\') { p++; continue; } if (*p == '"') { return p + 1; } }
        return NULL;
    }
    if (*p == '{' || *p == '[') {
        char close = *p == '{' ? '}' : ']'; bool obj = *p == '{';
        p = ota_json_skip_ws(p + 1, e);
        if (p < e && *p == close) { return p + 1; }
        for (;;) {
            if (obj) {
                p = ota_json_skip_value(p, e, depth + 1);
                if (!p) { return NULL; }
                p = ota_json_skip_ws(p, e);
                if (p >= e || *p != ':') { return NULL; }
                p++;
            }
            p = ota_json_skip_value(p, e, depth + 1);
            if (!p) { return NULL; }
            p = ota_json_skip_ws(p, e);
            if (p >= e) { return NULL; }
            if (*p == close) { return p + 1; }
            if (*p != ',') { return NULL; }
            p++;
        }
    }
    {
        const char *s = p;
        while (p < e && (*p == '-' || *p == '+' || *p == '.' || (*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z'))) { p++; }
        return p > s ? p : NULL;
    }
}
/* finds the value of a top-level key; vp and ve span the raw value. Returns false if absent or the text is not an object. */
static inline bool ota_json_find(const char *j, unsigned n, const char *key, const char **vp, const char **ve)
{
    const char *p = j, *e = j + n; size_t kl = strlen(key);
    p = ota_json_skip_ws(p, e);
    if (p >= e || *p != '{') { return false; }
    p = ota_json_skip_ws(p + 1, e);
    if (p < e && *p == '}') { return false; }
    while (p < e) {
        const char *ks, *kend, *v;
        p = ota_json_skip_ws(p, e);
        if (p >= e || *p != '"') { return false; }
        ks = p + 1; kend = ota_json_skip_value(p, e, 0);
        if (!kend) { return false; }
        p = ota_json_skip_ws(kend, e);
        if (p >= e || *p != ':') { return false; }
        v = ota_json_skip_ws(p + 1, e);
        p = ota_json_skip_value(v, e, 0);
        if (!p) { return false; }
        if ((size_t)(kend - 1 - ks) == kl && !memcmp(ks, key, kl)) { *vp = v; *ve = p; return true; }
        p = ota_json_skip_ws(p, e);
        if (p < e && *p == ',') { p++; continue; }
        return false;
    }
    return false;
}
/* a string value without escapes (names, versions); false if absent, escaped, too long or not a string */
static inline bool ota_json_str(const char *j, unsigned n, const char *key, char *out, unsigned cap)
{
    const char *v, *e;
    if (!ota_json_find(j, n, key, &v, &e) || e - v < 2 || *v != '"' || e[-1] != '"') { return false; }
    if ((unsigned)(e - v - 2) >= cap || memchr(v + 1, '\\', (size_t)(e - v - 2))) { return false; }
    memcpy(out, v + 1, (size_t)(e - v - 2)); out[e - v - 2] = 0;
    return true;
}
/* a non-negative integer (digits only, at most 15 of them; 1.0 style is refused) */
static inline bool ota_json_uint(const char *j, unsigned n, const char *key, uint64_t *out)
{
    const char *v, *e; uint64_t x = 0;
    if (!ota_json_find(j, n, key, &v, &e) || e == v || e - v > 15) { return false; }
    for (const char *p = v; p < e; p++) { if (*p < '0' || *p > '9') { return false; } x = x * 10 + (uint64_t)(*p - '0'); }
    *out = x; return true;
}
static inline bool ota_json_int(const char *j, unsigned n, const char *key, int64_t *out)
{
    const char *v, *e, *p; uint64_t x = 0; bool neg;
    if (!ota_json_find(j, n, key, &v, &e) || e == v) { return false; }
    neg = *v == '-'; p = v + neg;
    if (p == e || e - p > 15) { return false; }
    for (; p < e; p++) { if (*p < '0' || *p > '9') { return false; } x = x * 10 + (uint64_t)(*p - '0'); }
    *out = neg ? -(int64_t)x : (int64_t)x;
    return true;
}
static inline bool ota_json_bool(const char *j, unsigned n, const char *key, bool *out)
{
    const char *v, *e;
    if (!ota_json_find(j, n, key, &v, &e)) { return false; }
    if (e - v == 4 && !memcmp(v, "true", 4)) { *out = true; return true; }
    if (e - v == 5 && !memcmp(v, "false", 5)) { *out = false; return true; }
    return false;
}

/* a payload name as the manifest lists it: printable ASCII, no path separator, not . or .., not empty */
static inline bool ota_name_ok(const char *s)
{
    size_t n = strlen(s);
    if (!n || n >= OTA_NAME_MAX || !strcmp(s, ".") || !strcmp(s, "..")) { return false; }
    for (size_t i = 0; i < n; i++) { if (s[i] < 0x21 || s[i] > 0x7e || s[i] == '/' || s[i] == '\\') { return false; } }
    return true;
}

/* ---- the manifest the phone sends (the package's own OtaFileInfo.json, unchanged): names and sizes only, to serve slices ---- */
typedef struct { char name[OTA_NAME_MAX]; uint64_t size; uint64_t served_end; unsigned slices; } OtaFile;

/* reads the top-level array of objects; collects Name and Size of each. Returns the count, or -1 on a shape it cannot read. */
static inline int ota_manifest_files(const char *j, unsigned n, OtaFile *f, int cap)
{
    const char *p = j, *e = j + n; int k = 0;
    p = ota_json_skip_ws(p, e);
    if (p >= e || *p != '[') { return -1; }
    p = ota_json_skip_ws(p + 1, e);
    if (p < e && *p == ']') { return 0; }
    while (p < e) {
        const char *s = ota_json_skip_ws(p, e), *q = ota_json_skip_value(s, e, 0); uint64_t sz;
        if (!q || *s != '{' || k >= cap) { return -1; }
        memset(&f[k], 0, sizeof(f[k]));
        if (!ota_json_str(s, (unsigned)(q - s), "Name", f[k].name, sizeof(f[k].name)) || !ota_name_ok(f[k].name) ||
            !ota_json_uint(s, (unsigned)(q - s), "Size", &sz)) { return -1; }
        f[k].size = sz; k++;
        p = ota_json_skip_ws(q, e);
        if (p < e && *p == ',') { p++; continue; }
        if (p < e && *p == ']') { return k; }
        return -1;
    }
    return -1;
}

/* ---- the sender ---- */
enum { OTA_OFF, OTA_ARMED, OTA_Q, OTA_PULL, OTA_INSTALL, OTA_POSTQ, OTA_POSTDONE, OTA_CUT, OTA_ERR, OTA_STOP };
static const char *const ota_state_name[] = { "off", "armed", "queries", "pull", "install-phase", "post-install query", "post-install done", "cut", "glasses error", "stopped" };

typedef struct OtaSender OtaSender;
struct OtaSender {
    /* configuration */
    char version[96];            /* type 5 reply: {"OtaVersion":"<version>"} */
    uint64_t otasize;            /* type 3: {"OtaSize":n} */
    int mode;                    /* type 4: {"Mode":n} */
    uint64_t cut;                /* 0 = off; else stop answering once this many payload bytes were served */
    int64_t again;               /* 0 = off; else the time (ms) from which the package is sent once more, if the glasses then run another version */
    char queries[16];            /* the phone's opening queries, in order, e.g. "1,3,4" (types 1, 2, 3, 4, 11) */
    char *manifest; unsigned manifest_len;
    OtaFile files[OTA_FILES_MAX]; int nfiles;
    /* hooks (the glue fills them) */
    void *ctx;
    bool (*send)(void *ctx, const uint8_t *pl, unsigned n, const char *what);   /* one business-9 payload; false: busy, try later */
    void (*log)(void *ctx, const char *line);
    void (*event)(void *ctx, const char *what);                                  /* "goto-install", "cut", "error": snapshot points */
    int (*read)(void *ctx, const char *name, uint64_t off, unsigned len, uint8_t *buf);   /* 0 ok */
    /* state */
    int st; unsigned qi; int64_t t_sent; unsigned waiting_type;
    uint64_t served, requests; unsigned progress_last; int progress_seen;
    bool other_version, again_done;   /* the last post-install answer named another version than the package; the second sending has begun */
    bool link_epoch_used;        /* the opening queries ran on this connection */
    unsigned connections;
    /* a reply the glue could not take yet */
    uint8_t *pend; unsigned pend_len; char pend_what[96];
    uint8_t *buf;                /* scratch of OTA_FRAME_MAX */
};

static inline void ota_logf(OtaSender *o, const char *fmt, ...)
{
    char b[600]; va_list a;
    if (!o->log) { return; }
    va_start(a, fmt); vsnprintf(b, sizeof(b), fmt, a); va_end(a);
    o->log(o->ctx, b);
}

/* a reply leaves now if the glue takes it, otherwise it waits in pend (one at a time: the glasses ask one thing at a time) */
static inline bool ota_emit(OtaSender *o, unsigned type, const char *json, unsigned jl, const uint8_t *data, unsigned dl, const char *what)
{
    unsigned n;
    if (o->pend_len) { ota_logf(o, "HARNESS-ERROR a second reply while one waits: type %u (%s) dropped, waiting: %s", type, what, o->pend_what); return false; }
    n = ota_pb_build(o->pend, OTA_FRAME_MAX - 16, type, json, jl, data, dl);
    if (!n) { ota_logf(o, "HARNESS-ERROR reply type %u does not fit a frame (json %u, data %u)", type, jl, dl); return false; }
    o->pend_len = n; snprintf(o->pend_what, sizeof(o->pend_what), "%s", what);
    if (o->send && o->send(o->ctx, o->pend, n, o->pend_what)) { o->pend_len = 0; }
    return true;
}

static inline void ota_flush(OtaSender *o)
{
    if (o->pend_len && o->send && o->send(o->ctx, o->pend, o->pend_len, o->pend_what)) { o->pend_len = 0; }
}

static inline int ota_query_type(const OtaSender *o, unsigned i)
{
    unsigned k = 0; const char *p = o->queries;
    while (*p) {
        int v = atoi(p);
        if (k == i) { return v; }
        k++;
        while (*p && *p != ',') { p++; }
        if (*p == ',') { p++; }
    }
    return 0;
}

static inline void ota_send_query(OtaSender *o, int64_t now)
{
    int t = ota_query_type(o, o->qi); char js[96]; unsigned jl = 0;
    if (t == 3) { jl = (unsigned)snprintf(js, sizeof(js), "{\"OtaSize\":%" PRIu64 "}", o->otasize); }
    else if (t == 4) { jl = (unsigned)snprintf(js, sizeof(js), "{\"Mode\":%d}", o->mode); }
    o->waiting_type = (unsigned)t; o->t_sent = now;
    ota_logf(o, "TX type %d (phone query %u)%s%.*s", t, o->qi + 1, jl ? " " : " empty", (int)jl, js);
    ota_emit(o, (unsigned)t, js, jl, NULL, 0, "phone query");
}

/* the link is up and the app layer authenticated: open (first time) or ask what runs now (after the install) */
static inline void ota_link_ready(OtaSender *o, int64_t now)
{
    o->connections++;
    if (o->st == OTA_ARMED) {
        o->st = OTA_Q; o->qi = 0;
        ota_logf(o, "START connection %u: opening queries %s, then the glasses pull (version %s, OtaSize %" PRIu64 ", Mode %d, %d manifest files, %u manifest bytes)",
                 o->connections, o->queries, o->version, o->otasize, o->mode, o->nfiles, o->manifest_len);
        ota_send_query(o, now);
    } else if (o->st == OTA_INSTALL || o->st == OTA_CUT || o->st == OTA_ERR || o->st == OTA_POSTDONE) {
        ota_logf(o, "LINK connection %u after state %s: one installed-OS query (type 1)", o->connections, ota_state_name[o->st]);
        o->st = OTA_POSTQ; o->waiting_type = 1; o->t_sent = now;
        ota_logf(o, "TX type 1 (post query) empty");
        ota_emit(o, 1, NULL, 0, NULL, 0, "post query");
    }
}

static inline const OtaFile *ota_file(const OtaSender *o, const char *name)
{
    for (int i = 0; i < o->nfiles; i++) { if (!strcmp(o->files[i].name, name)) { return &o->files[i]; } }
    return NULL;
}

static inline void ota_on_slice(OtaSender *o, const char *j, unsigned jl)
{
    char name[OTA_NAME_MAX], js[256]; uint64_t start, size; OtaFile *f; unsigned n;
    if (!ota_json_str(j, jl, "Name", name, sizeof(name)) || !ota_json_uint(j, jl, "Start", &start) || !ota_json_uint(j, jl, "Size", &size)) {
        ota_logf(o, "RX type 7 unreadable request: %.*s", (int)(jl > 200 ? 200 : jl), j); return;
    }
    f = (OtaFile *)ota_file(o, name);
    if (!f || !size || size > OTA_SLICE_MAX || start >= f->size || size > f->size - start) {
        ota_logf(o, "RX type 7 request outside the package, not answered: Name=%s Start=%" PRIu64 " Size=%" PRIu64 "%s", name, start, size, f ? "" : " (not in the manifest)");
        return;
    }
    if (o->cut && o->served + size > o->cut) {
        ota_logf(o, "CUT the phone stops answering: served %" PRIu64 " bytes, limit %" PRIu64 "; request Name=%s Start=%" PRIu64 " Size=%" PRIu64 " left unanswered",
                 o->served, o->cut, name, start, size);
        o->st = OTA_CUT;
        if (o->event) { o->event(o->ctx, "cut"); }
        return;
    }
    if (o->read(o->ctx, name, start, (unsigned)size, o->buf)) { ota_logf(o, "HARNESS-ERROR cannot read %s at %" PRIu64 " (%" PRIu64 " bytes)", name, start, size); return; }
    n = (unsigned)snprintf(js, sizeof(js), "{\"Name\":\"%s\",\"Start\":%" PRIu64 ",\"Size\":%" PRIu64 "}", name, start, size);
    if (!f->slices) { ota_logf(o, "FILE begin %s size %" PRIu64 " first request Start=%" PRIu64 " Size=%" PRIu64, name, f->size, start, size); }
    f->slices++; o->requests++; o->served += size;
    ota_logf(o, "SLICE %s Start=%" PRIu64 " Size=%" PRIu64 " served=%" PRIu64, name, start, size, o->served);
    if (start + size > f->served_end) { f->served_end = start + size; }
    ota_emit(o, 7, js, n, o->buf, (unsigned)size, "slice");
    if (start + size == f->size) {
        ota_logf(o, "FILE end %s: %u slices, last Start=%" PRIu64 " Size=%" PRIu64 "; total served %" PRIu64 " bytes in %" PRIu64 " slices", name, f->slices, start, size, o->served, o->requests);
    }
}

/* one business-9 envelope from the glasses */
static inline void ota_on_pb(OtaSender *o, const OtaPb *pb, int64_t now)
{
    const char *j = (const char *)pb->msg; unsigned jl = pb->have_msg ? pb->msg_len : 0;
    unsigned t = (unsigned)pb->type;
    if (o->st == OTA_OFF || o->st == OTA_STOP) { return; }
    if (t == 8) {
        uint64_t pr = 0;
        if (ota_json_uint(j, jl, "Progress", &pr) && (!o->progress_seen || pr != o->progress_last)) {
            if (!o->progress_seen || pr / 10 != o->progress_last / 10 || pr == 100) { ota_logf(o, "RX type 8 Progress %" PRIu64, pr); }
            o->progress_last = (unsigned)pr; o->progress_seen = 1;
        }
        return;
    }
    ota_logf(o, "RX type %u%s%.*s%s", t, jl ? " " : " (no message)", (int)(jl > 300 ? 300 : jl), jl ? j : "", jl > 300 ? "..." : "");
    if (o->st == OTA_CUT && t != 1) { ota_logf(o, "CUT: not answered"); return; }
    switch (t) {
    case 1: case 2: case 3: case 4: case 11:
        if (o->st == OTA_POSTQ && t == 1) { char ov[96]; o->other_version = ota_json_str(j, jl, "OsVersion", ov, sizeof(ov)) && strcmp(ov, o->version) != 0; o->st = OTA_POSTDONE; o->waiting_type = 0; ota_logf(o, "POST installed OS reply received"); if (o->event) { o->event(o->ctx, "post-query"); } return; }
        if (o->st != OTA_Q || t != o->waiting_type) { ota_logf(o, "reply type %u not awaited (state %s, awaiting %u)", t, ota_state_name[o->st], o->waiting_type); return; }
        if (t == 3 || t == 4) {
            bool r = false;
            if (!ota_json_bool(j, jl, "Result", &r) || !r) { ota_logf(o, "STOP the glasses refused query type %u", t); o->st = OTA_STOP; return; }
        }
        o->qi++; o->waiting_type = 0;
        if (ota_query_type(o, o->qi)) { ota_send_query(o, now); } else { o->st = OTA_PULL; ota_logf(o, "queries done; waiting for the glasses' requests"); }
        return;
    case 5: {
        char js[160]; unsigned n = (unsigned)snprintf(js, sizeof(js), "{\"OtaVersion\":\"%s\"}", o->version);
        if (o->st == OTA_Q) { o->st = OTA_PULL; }
        ota_logf(o, "TX type 5 %s", js);
        ota_emit(o, 5, js, n, NULL, 0, "target version");
        return;
    }
    case 6:
        if (o->st == OTA_Q) { o->st = OTA_PULL; }
        ota_logf(o, "TX type 6 manifest, %u bytes (the package's own OtaFileInfo.json, unchanged)", o->manifest_len);
        ota_emit(o, 6, o->manifest, o->manifest_len, NULL, 0, "manifest");
        return;
    case 7:
        if (o->st == OTA_Q) { o->st = OTA_PULL; }
        ota_on_slice(o, j, jl);
        return;
    case 9:
        ota_logf(o, "INSTALL the glasses announced the install phase (type 9): served %" PRIu64 " bytes in %" PRIu64 " slices", o->served, o->requests);
        for (int i = 0; i < o->nfiles; i++) {
            ota_logf(o, "FILESUM %s size %" PRIu64 " slices %u served_to %" PRIu64 "%s", o->files[i].name, o->files[i].size, o->files[i].slices, o->files[i].served_end,
                     o->files[i].slices ? (o->files[i].served_end == o->files[i].size ? " whole" : " PART") : " not requested");
        }
        o->st = OTA_INSTALL;
        if (o->event) { o->event(o->ctx, "goto-install"); }
        return;
    case 10:
        ota_logf(o, "ERROR the glasses reported a transfer failure (type 10)");
        o->st = OTA_ERR;
        if (o->event) { o->event(o->ctx, "error"); }
        return;
    default:
        ota_logf(o, "type %u not handled", t);
        return;
    }
}

/* a whole frame from the glasses on business 9: the payload after the business byte */
static inline void ota_on_payload(OtaSender *o, const uint8_t *pl, unsigned n, int64_t now)
{
    OtaPb pb; int r = ota_pb_parse(pl, n, &pb);
    if (r) { ota_logf(o, "RX business 9 payload of %u bytes is not an envelope (%d)", n, r); return; }
    ota_on_pb(o, &pb, now);
}

/* called often: sends a waiting reply, notes a missing answer (it never resends on its own: the glasses drive the transfer) */
static inline void ota_tick(OtaSender *o, int64_t now)
{
    ota_flush(o);
    if (o->st == OTA_Q && o->waiting_type && now - o->t_sent > 20000) {
        ota_logf(o, "STOP no reply to query type %u within 20 s", o->waiting_type);
        o->st = OTA_STOP;
    }
}

/* called only while the link is up and authenticated: after a fallback the phone sends the same package a second time, once */
static inline void ota_again_tick(OtaSender *o, int64_t now)
{
    if (!o->again || o->again_done || now < o->again || o->st != OTA_POSTDONE || !o->other_version || o->pend_len) { return; }
    o->again_done = true; o->st = OTA_Q; o->qi = 0; o->served = o->requests = 0; o->progress_seen = 0; o->progress_last = 0;
    for (int i = 0; i < o->nfiles; i++) { o->files[i].slices = 0; o->files[i].served_end = 0; }
    ota_logf(o, "START again on connection %u: the glasses run another version than the package; opening queries %s", o->connections, o->queries);
    ota_send_query(o, now);
}

/* setup from a package folder: <dir>/OtaFileInfo.json is sent as it is; the files beside it are served. 0 ok. */
static inline int ota_setup(OtaSender *o, const char *manifest_text, unsigned len, char *err, unsigned errcap)
{
    o->manifest = malloc(len + 1);
    o->pend = malloc(OTA_FRAME_MAX); o->buf = malloc(OTA_SLICE_MAX);
    if (!o->manifest || !o->pend || !o->buf) { snprintf(err, errcap, "out of memory"); return -1; }
    memcpy(o->manifest, manifest_text, len); o->manifest[len] = 0; o->manifest_len = len;
    o->nfiles = ota_manifest_files(o->manifest, len, o->files, OTA_FILES_MAX);
    if (o->nfiles <= 0) { snprintf(err, errcap, "the manifest is not an array of {Name, Size} objects"); return -1; }
    if (!o->queries[0]) { snprintf(o->queries, sizeof(o->queries), "1,3,4"); }
    for (unsigned i = 0; ota_query_type(o, i); i++) {
        int t = ota_query_type(o, i);
        if (t != 1 && t != 2 && t != 3 && t != 4 && t != 11) { snprintf(err, errcap, "query list holds type %d (allowed 1, 2, 3, 4, 11)", t); return -1; }
    }
    if (!o->mode) { o->mode = 2; }
    o->st = OTA_ARMED;
    return 0;
}
#endif
