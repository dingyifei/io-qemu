/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Host test of hw/arm/ours_ota_core.h (the virtual phone's firmware sender, H111 and H113). No emulator, no firmware.
 *   ota_test            unit checks: CRC-16/XMODEM check value, frame layout, protobuf envelope round trip and hostile input,
 *                       the JSON reader, names, the manifest reader, and the sender against a stub glasses (queries, the pull,
 *                       requests outside the package, a busy link, the cut, a missing reply, the post-install query)
 *   ota_test replay DIR QUERIES OTASIZE VERSION   the stub glasses pull every file of DIR/OtaFileInfo.json in manifest order in slices of 51,200
 *                       bytes and check each reply against the file; prints one transcript line per message for
 *                       tests/ours/ota_replay_test.py, which compares it with a flash summary the user supplies
 * Build and run: tests/ours/run-ota-test.sh (ASan + UBSan; exit 0 = pass). Synthetic values only. */
#include "ours_ota_core.h"
#include <assert.h>

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)
static uint32_t rs = 0x9e3779b9u;
static uint32_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 17; rs ^= rs << 5; return rs; }

/* ---- a stub link: what the sender sends lands here; the stub glasses read it ---- */
static uint8_t sent[OTA_FRAME_MAX]; static unsigned sent_len, sent_count; static int busy;
static char logs[64][600]; static unsigned nlogs; static char last_event[32]; static int verbose;
static const char *pkg_dir; static uint64_t mem_size;
static bool st_send(void *c, const uint8_t *pl, unsigned n, const char *what)
{
    (void)c; (void)what;
    if (busy) { busy--; return false; }
    assert(n <= sizeof(sent)); memcpy(sent, pl, n); sent_len = n; sent_count++;
    return true;
}
static void st_log(void *c, const char *l) { (void)c; snprintf(logs[nlogs % 64], 600, "%s", l); nlogs++; if (verbose) { printf("  log: %s\n", l); } }
static void st_event(void *c, const char *w) { (void)c; snprintf(last_event, sizeof(last_event), "%s", w); }
static int st_read(void *c, const char *name, uint64_t off, unsigned len, uint8_t *buf)
{
    (void)c;
    if (pkg_dir) {
        char p[1024]; FILE *f; int r = -1;
        snprintf(p, sizeof(p), "%s/%s", pkg_dir, name);
        f = fopen(p, "rb");
        if (f && !fseeko(f, (off_t)off, SEEK_SET) && fread(buf, 1, len, f) == len) { r = 0; }
        if (f) { fclose(f); }
        return r;
    }
    if (off + len > mem_size) { return -1; }
    for (unsigned i = 0; i < len; i++) { buf[i] = (uint8_t)((off + i) * 7 + 3); }   /* synthetic content: byte = (offset*7+3) mod 256 */
    return 0;
}
static bool log_has(const char *s) { for (unsigned i = 0; i < nlogs && i < 64; i++) { if (strstr(logs[i], s)) { return true; } } return false; }

/* the stub glasses: send one envelope to the sender */
static void glasses(OtaSender *o, unsigned type, const char *json, int64_t now)
{
    uint8_t b[512]; unsigned n = ota_pb_build(b, sizeof(b), type, json, json ? (unsigned)strlen(json) : 0, NULL, 0);
    assert(n);
    sent_len = 0;
    ota_on_payload(o, b, n, now);
}
/* what the sender sent last: its envelope */
static bool last(OtaPb *pb) { return sent_len && !ota_pb_parse(sent, sent_len, pb); }
static bool msg_is(const OtaPb *pb, const char *s) { return pb->have_msg && pb->msg_len == strlen(s) && !memcmp(pb->msg, s, pb->msg_len); }

static void setup(OtaSender *o, const char *manifest, const char *queries, uint64_t cut)
{
    char err[200];
    free(o->manifest); free(o->pend); free(o->buf);
    memset(o, 0, sizeof(*o));
    snprintf(o->version, sizeof(o->version), "Example OS 9.9.9");
    o->otasize = 123456; o->cut = cut;
    if (queries) { snprintf(o->queries, sizeof(o->queries), "%s", queries); }
    o->send = st_send; o->log = st_log; o->event = st_event; o->read = st_read;
    CHECK(ota_setup(o, manifest, (unsigned)strlen(manifest), err, sizeof(err)) == 0);
    nlogs = 0; last_event[0] = 0; sent_len = 0; busy = 0;
}

static void unit(void)
{
    uint8_t f[300], pl[200], big[OTA_FRAME_MAX]; OtaPb pb; unsigned n;
    /* CRC-16/XMODEM: the standard check value of "123456789" is 0x31c3 */
    CHECK(ota_crc16((const uint8_t *)"123456789", 9) == 0x31c3);
    /* frame: AA 55, L = payload + 4, msgno, type, business, payload, CRC over offset 4.. */
    n = ota_frame(f, sizeof(f), 0x1234, 0, 9, (const uint8_t *)"\x08\x01\x10\x01", 4);
    CHECK(n == 14 && f[0] == 0xaa && f[1] == 0x55 && f[2] == 0 && f[3] == 8 && f[4] == 0x12 && f[5] == 0x34 && f[6] == 0 && f[7] == 9);
    CHECK(((f[12] << 8) | f[13]) == ota_crc16(f + 4, 8));
    CHECK(ota_frame(f, sizeof(f), 1, 0x02, 9, pl, 1) == 0);     /* address flag: not the plain form */
    CHECK(ota_frame(f, sizeof(f), 1, 0x80, 9, pl, 1) == 0);     /* slice header: not the plain form */
    CHECK(ota_frame(f, 10, 1, 0, 9, pl, 10) == 0);              /* does not fit */
    CHECK(ota_frame(big, sizeof(big), 1, 0, 9, big, 0xfffc) == 0);   /* L = 0x10000 does not fit 16 bits */
    /* envelope round trip with a whole slice (3-byte varint length) */
    {
        static uint8_t data[OTA_SLICE_MAX]; const char *js = "{\"Name\":\"a.bin\",\"Start\":0,\"Size\":51200}";
        for (unsigned i = 0; i < sizeof(data); i++) { data[i] = (uint8_t)rnd(); }
        n = ota_pb_build(big, sizeof(big), 7, js, (unsigned)strlen(js), data, sizeof(data));
        CHECK(n == 4 + 2 + strlen(js) + 1 + 3 + sizeof(data));
        CHECK(!ota_pb_parse(big, n, &pb) && pb.type == 7 && pb.version == 1 && msg_is(&pb, js) && pb.data_len == sizeof(data) && !memcmp(pb.data, data, sizeof(data)));
        CHECK(ota_frame(big, sizeof(big), 7, 0, 9, big, n) == n + 10);   /* the whole slice fits one plain frame */
    }
    /* envelope: empty message and data are left out; a bodyless type 9 is 08 01 10 09 */
    n = ota_pb_build(pl, sizeof(pl), 9, NULL, 0, NULL, 0);
    CHECK(n == 4 && !memcmp(pl, "\x08\x01\x10\x09", 4));
    /* hostile envelopes */
    CHECK(ota_pb_parse((const uint8_t *)"\x08", 1, &pb) < 0);                    /* truncated varint */
    CHECK(ota_pb_parse((const uint8_t *)"\x10\x07\x1a\x05" "ab", 6, &pb) < 0);      /* length past the end */
    CHECK(ota_pb_parse((const uint8_t *)"\x10\x07\x1b", 3, &pb) < 0);            /* wire type 3 */
    CHECK(ota_pb_parse((const uint8_t *)"\x08\x01", 2, &pb) < 0);                /* no type */
    CHECK(ota_pb_parse((const uint8_t *)"\x10\x07\x2d\x01\x02\x03\x04", 7, &pb) == 0 && pb.type == 7);   /* unknown fixed32 skipped */
    CHECK(ota_pb_parse((const uint8_t *)"\x10\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\x01", 12, &pb) < 0);   /* varint too long */
    for (int k = 0; k < 20000; k++) {   /* random input: no crash, no read past the end (ASan) */
        unsigned m = rnd() % 64; uint8_t *r = malloc(m ? m : 1);
        for (unsigned i = 0; i < m; i++) { r[i] = (uint8_t)rnd(); }
        (void)ota_pb_parse(r, m, &pb); free(r);
    }
    /* JSON reader */
    {
        const char *j = "{ \"OsVersion\" : \"Example OS 1.2.3\", \"Nested\":{\"Name\":\"x\",\"a\":[1,{\"b\":2}]}, \"Name\":\"real.bin\", \"Start\":  512 , \"Size\":51200, \"Result\":true, \"Neg\":-5, \"Esc\":\"a\\\"b\" }";
        char s[64]; uint64_t u; int64_t i; bool b;
        CHECK(ota_json_str(j, (unsigned)strlen(j), "OsVersion", s, sizeof(s)) && !strcmp(s, "Example OS 1.2.3"));
        CHECK(ota_json_str(j, (unsigned)strlen(j), "Name", s, sizeof(s)) && !strcmp(s, "real.bin"));   /* the nested Name is not the top-level one */
        CHECK(ota_json_uint(j, (unsigned)strlen(j), "Start", &u) && u == 512);
        CHECK(ota_json_uint(j, (unsigned)strlen(j), "Size", &u) && u == 51200);
        CHECK(ota_json_bool(j, (unsigned)strlen(j), "Result", &b) && b);
        CHECK(!ota_json_uint(j, (unsigned)strlen(j), "Neg", &u) && ota_json_int(j, (unsigned)strlen(j), "Neg", &i) && i == -5);
        CHECK(!ota_json_str(j, (unsigned)strlen(j), "Esc", s, sizeof(s)));        /* escaped strings are refused */
        CHECK(!ota_json_str(j, (unsigned)strlen(j), "Missing", s, sizeof(s)));
        CHECK(!ota_json_str(j, (unsigned)strlen(j), "OsVersion", s, 5));          /* does not fit */
        CHECK(!ota_json_uint("{\"Size\":1.5}", 12, "Size", &u));
        CHECK(!ota_json_uint("{\"Size\":\"5\"}", 12, "Size", &u));
        CHECK(!ota_json_bool("[true]", 6, "x", &b));
        CHECK(!ota_json_uint("{\"Size\":5", 9, "Size", &u) || u == 5);           /* unterminated object: either refused or the value */
        {
            char deep[200]; memset(deep, '[', sizeof(deep)); deep[0] = '{'; memcpy(deep + 1, "\"a\":", 4);
            CHECK(!ota_json_uint(deep, sizeof(deep), "b", &u));                     /* nesting beyond 16: refused, no recursion blow-up */
        }
        for (int k = 0; k < 20000; k++) {
            char r[48]; unsigned m = rnd() % sizeof(r); static const char al[] = "{}[]\":, ab01\\-tfe";
            for (unsigned q = 0; q < m; q++) { r[q] = al[rnd() % (sizeof(al) - 1)]; }
            (void)ota_json_str(r, m, "a", s, sizeof(s)); (void)ota_json_uint(r, m, "b", &u); (void)ota_json_bool(r, m, "a", &b);
        }
    }
    /* names */
    CHECK(ota_name_ok("image_a.bin") && ota_name_ok("com.example.x.pkg"));
    CHECK(!ota_name_ok("") && !ota_name_ok(".") && !ota_name_ok("..") && !ota_name_ok("a/b") && !ota_name_ok("a\\b") && !ota_name_ok("a b") && !ota_name_ok("\x7f"));
    /* manifest reader */
    {
        OtaFile fl[4];
        const char *m = "[{\"Name\":\"a.bin\",\"Size\":10,\"Md5\":\"x\",\"Kind\":1,\"Where\":\"0\",\"Path\":\"\"},{\"Name\":\"b\",\"Size\":0}]";
        CHECK(ota_manifest_files(m, (unsigned)strlen(m), fl, 4) == 2 && !strcmp(fl[0].name, "a.bin") && fl[0].size == 10 && fl[1].size == 0);
        CHECK(ota_manifest_files("{\"Files\":[]}", 12, fl, 4) == -1);
        CHECK(ota_manifest_files("[{\"Name\":\"../x\",\"Size\":1}]", 26, fl, 4) == -1);
        CHECK(ota_manifest_files("[{\"Name\":\"a\"}]", 14, fl, 4) == -1);
        CHECK(ota_manifest_files("[{\"Name\":\"a\",\"Size\":1},{\"Name\":\"b\",\"Size\":1},{\"Name\":\"c\",\"Size\":1}]", 66, fl, 2) == -1);
    }
}

static const char *M2 = "[{\"Name\":\"one.bin\",\"Size\":120000,\"Md5\":\"00\",\"Kind\":1,\"Where\":\"0\",\"Path\":\"\"},"
                        "{\"Name\":\"two.bin\",\"Size\":7,\"Md5\":\"00\",\"Kind\":3,\"Where\":\"M\",\"Path\":\"two.bin\"}]";

static void sender(void)
{
    static OtaSender o; OtaPb pb; char js[200];
    mem_size = 120000;
    /* 1. the opening queries, in order, each sent only after the previous reply */
    setup(&o, M2, NULL, 0);
    CHECK(o.st == OTA_ARMED && o.nfiles == 2);
    ota_link_ready(&o, 1000);
    CHECK(last(&pb) && pb.type == 1 && !pb.have_msg);
    glasses(&o, 1, "{\"OsVersion\":\"Example OS 1.2.3\",\"Extra\":\"ignored\"}", 1100);
    CHECK(last(&pb) && pb.type == 3 && msg_is(&pb, "{\"OtaSize\":123456}"));
    glasses(&o, 3, "{\"Result\":true}", 1200);
    CHECK(last(&pb) && pb.type == 4 && msg_is(&pb, "{\"Mode\":2}"));
    glasses(&o, 4, "{\"Result\":true}", 1300);
    CHECK(sent_len == 0 && o.st == OTA_PULL);
    /* 2. the pull */
    glasses(&o, 5, NULL, 2300);
    CHECK(last(&pb) && pb.type == 5 && msg_is(&pb, "{\"OtaVersion\":\"Example OS 9.9.9\"}"));
    glasses(&o, 6, "{\"OtaVersion\":\"Example OS 9.9.9\"}", 2400);
    CHECK(last(&pb) && pb.type == 6 && pb.msg_len == strlen(M2) && !memcmp(pb.msg, M2, pb.msg_len));
    glasses(&o, 7, "{\"Name\":\"one.bin\",\"Start\":0,\"Size\":51200}", 2500);
    CHECK(last(&pb) && pb.type == 7 && msg_is(&pb, "{\"Name\":\"one.bin\",\"Start\":0,\"Size\":51200}") && pb.data_len == 51200 && pb.data[0] == 3 && pb.data[1] == 10);
    glasses(&o, 7, "{\"Name\":\"one.bin\",\"Start\":102400,\"Size\":17600}", 2600);
    CHECK(last(&pb) && pb.data_len == 17600 && pb.data[0] == (uint8_t)(102400 * 7 + 3));
    CHECK(log_has("FILE end one.bin"));
    /* 3. requests outside the package are not answered */
    glasses(&o, 7, "{\"Name\":\"three.bin\",\"Start\":0,\"Size\":7}", 2700); CHECK(sent_len == 0 && log_has("not in the manifest"));
    glasses(&o, 7, "{\"Name\":\"two.bin\",\"Start\":7,\"Size\":1}", 2700); CHECK(sent_len == 0);
    glasses(&o, 7, "{\"Name\":\"two.bin\",\"Start\":2,\"Size\":6}", 2700); CHECK(sent_len == 0);
    glasses(&o, 7, "{\"Name\":\"one.bin\",\"Start\":0,\"Size\":51201}", 2700); CHECK(sent_len == 0);
    glasses(&o, 7, "{\"Name\":\"one.bin\",\"Start\":0,\"Size\":0}", 2700); CHECK(sent_len == 0);
    glasses(&o, 7, "{\"Name\":\"../one.bin\",\"Start\":0,\"Size\":1}", 2700); CHECK(sent_len == 0);
    glasses(&o, 7, "{\"Start\":0,\"Size\":1}", 2700); CHECK(sent_len == 0 && log_has("unreadable request"));
    /* 4. a busy link: the reply waits and leaves on a later tick */
    busy = 2;
    glasses(&o, 7, "{\"Name\":\"two.bin\",\"Start\":0,\"Size\":7}", 2800);
    CHECK(sent_len == 0 && o.pend_len);
    ota_tick(&o, 2810); CHECK(sent_len == 0);
    ota_tick(&o, 2820); CHECK(last(&pb) && pb.type == 7 && pb.data_len == 7 && !o.pend_len);
    /* 5. progress is only logged; the install phase announcement ends the pull and asks for a snapshot */
    glasses(&o, 8, "{\"Progress\":50}", 2900); CHECK(sent_len == 0);
    glasses(&o, 9, NULL, 3000);
    CHECK(o.st == OTA_INSTALL && !strcmp(last_event, "goto-install") && log_has("FILESUM one.bin size 120000 slices 2") && sent_len == 0);
    /* 6. after the reboot: one installed-OS query, nothing else */
    ota_link_ready(&o, 90000);
    CHECK(last(&pb) && pb.type == 1 && o.st == OTA_POSTQ);
    glasses(&o, 1, "{\"OsVersion\":\"Example OS 9.9.9\"}", 90100);
    CHECK(o.st == OTA_POSTDONE && sent_len == 0 && !strcmp(last_event, "post-query"));
    glasses(&o, 5, NULL, 90200);   /* a late request after the install is still answered (the glasses drive) */
    CHECK(last(&pb) && pb.type == 5);

    ota_again_tick(&o, 9999999); CHECK(o.st == OTA_POSTDONE);   /* off by default */
    /* 6b. the second sending: only after its time, only when another version runs, only once */
    for (int same = 0; same < 2; same++) {
        setup(&o, M2, "4", 0); o.again = 200000;
        ota_link_ready(&o, 1000); glasses(&o, 4, "{\"Result\":true}", 1100);
        glasses(&o, 7, "{\"Name\":\"two.bin\",\"Start\":0,\"Size\":7}", 1200); glasses(&o, 9, NULL, 3000);
        ota_again_tick(&o, 250000); CHECK(o.st == OTA_INSTALL);
        ota_link_ready(&o, 90000); glasses(&o, 1, same ? "{\"OsVersion\":\"Example OS 9.9.9\"}" : "{\"OsVersion\":\"Example OS 1.1.1\"}", 90100);
        ota_again_tick(&o, 199999); CHECK(o.st == OTA_POSTDONE);
        ota_again_tick(&o, 200000);
        if (same) { CHECK(o.st == OTA_POSTDONE && sent_len == 0); continue; }
        CHECK(o.st == OTA_Q && last(&pb) && pb.type == 4 && o.served == 0 && log_has("START again"));
        glasses(&o, 4, "{\"Result\":true}", 200100); CHECK(o.st == OTA_PULL);
        glasses(&o, 7, "{\"Name\":\"two.bin\",\"Start\":0,\"Size\":7}", 200200); CHECK(last(&pb) && pb.data_len == 7 && o.served == 7);
        glasses(&o, 9, NULL, 200300); ota_link_ready(&o, 300000); glasses(&o, 1, "{\"OsVersion\":\"Example OS 1.1.1\"}", 300100);
        ota_again_tick(&o, 400000); CHECK(o.st == OTA_POSTDONE);
    }

    /* 7. refusal of the size query stops the sender */
    setup(&o, M2, "3,4", 0);
    ota_link_ready(&o, 1000); CHECK(last(&pb) && pb.type == 3);
    glasses(&o, 3, "{\"Result\":false}", 1100); CHECK(o.st == OTA_STOP && sent_len == 0);
    glasses(&o, 5, NULL, 1200); CHECK(sent_len == 0);
    /* 8. no reply within 20 s stops the sender */
    setup(&o, M2, "1", 0);
    ota_link_ready(&o, 1000); ota_tick(&o, 20999); CHECK(o.st == OTA_Q); ota_tick(&o, 21001); CHECK(o.st == OTA_STOP);
    /* 9. the cut: the request that would pass the limit stays unanswered, an event asks for a snapshot, later requests too */
    setup(&o, M2, "4", 60000);
    ota_link_ready(&o, 1000); glasses(&o, 4, "{\"Result\":true}", 1100);
    glasses(&o, 7, "{\"Name\":\"one.bin\",\"Start\":0,\"Size\":51200}", 1200); CHECK(last(&pb) && pb.data_len == 51200);
    glasses(&o, 7, "{\"Name\":\"one.bin\",\"Start\":51200,\"Size\":51200}", 1300);
    CHECK(sent_len == 0 && o.st == OTA_CUT && !strcmp(last_event, "cut"));
    glasses(&o, 7, "{\"Name\":\"one.bin\",\"Start\":51200,\"Size\":51200}", 21300); CHECK(sent_len == 0);
    ota_link_ready(&o, 50000); CHECK(last(&pb) && pb.type == 1);   /* after a restart: only the installed-OS query */
    /* 10. a glasses error */
    setup(&o, M2, "4", 0);
    ota_link_ready(&o, 1000); glasses(&o, 4, "{\"Result\":true}", 1100);
    glasses(&o, 10, "{\"errcode\":8}", 1200); CHECK(o.st == OTA_ERR && !strcmp(last_event, "error"));
    /* 11. bad setups */
    {
        char err[200]; static OtaSender b;
        memset(&b, 0, sizeof(b)); CHECK(ota_setup(&b, "{}", 2, err, sizeof(err)) != 0);
        memset(&b, 0, sizeof(b)); snprintf(b.queries, sizeof(b.queries), "1,7"); CHECK(ota_setup(&b, M2, (unsigned)strlen(M2), err, sizeof(err)) != 0);
    }
    (void)js;
}

/* replay: the stub glasses pull DIR's manifest files in order, 51,200 bytes at a time; one transcript line per message */
static int replay(const char *dir, const char *queries, uint64_t otasize, const char *version)
{
    static OtaSender o; OtaPb pb; char p[1024], err[200], js[300]; FILE *f; long n; char *m; int64_t t = 1000;
    pkg_dir = dir;
    snprintf(p, sizeof(p), "%s/OtaFileInfo.json", dir);
    f = fopen(p, "rb"); if (!f) { printf("cannot read %s\n", p); return 2; }
    fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET); m = malloc((size_t)n); if (fread(m, 1, (size_t)n, f) != (size_t)n) { return 2; } fclose(f);
    memset(&o, 0, sizeof(o)); snprintf(o.version, sizeof(o.version), "%s", version); o.otasize = otasize; snprintf(o.queries, sizeof(o.queries), "%s", queries);
    o.send = st_send; o.log = st_log; o.event = st_event; o.read = st_read;
    if (ota_setup(&o, m, (unsigned)n, err, sizeof(err))) { printf("setup: %s\n", err); return 2; }
    ota_link_ready(&o, t);
    while (last(&pb) && o.st == OTA_Q) {   /* the opening queries: the stub glasses accept each one */
        unsigned ty = (unsigned)pb.type;
        printf("tx %u%s%.*s\n", ty, pb.have_msg ? " " : "", (int)pb.msg_len, pb.have_msg ? (const char *)pb.msg : "");
        printf("rx %u\n", ty);
        glasses(&o, ty, ty == 1 ? "{\"OsVersion\":\"Example OS 1.0.0\",\"Extra\":\"ignored\"}" : "{\"Result\":true}", t += 10);
    }
    printf("rx 5\n"); glasses(&o, 5, NULL, t += 10); CHECK(last(&pb) && pb.type == 5); printf("tx 5 %.*s\n", (int)pb.msg_len, (const char *)pb.msg);
    snprintf(js, sizeof(js), "{\"OtaVersion\":\"%s\"}", version); printf("rx 6\n"); glasses(&o, 6, js, t += 10); CHECK(last(&pb) && pb.type == 6);
    printf("tx 6 bytes=%u\n", pb.msg_len);
    for (int i = 0; i < o.nfiles; i++) {
        uint64_t sz = o.files[i].size, at = 0; unsigned slices = 0, first = 0, lastn = 0;
        FILE *pf; uint8_t *want;
        snprintf(p, sizeof(p), "%s/%s", dir, o.files[i].name);
        pf = fopen(p, "rb"); want = malloc(OTA_SLICE_MAX);
        while (at < sz) {
            unsigned len = (unsigned)(sz - at < OTA_SLICE_MAX ? sz - at : OTA_SLICE_MAX);
            snprintf(js, sizeof(js), "{\"Name\":\"%s\",\"Start\":%" PRIu64 ",\"Size\":%u}", o.files[i].name, at, len);
            glasses(&o, 7, js, t += 10);
            if (!last(&pb) || pb.type != 7 || !msg_is(&pb, js) || pb.data_len != len) { printf("FAIL reply to %s\n", js); fails++; break; }
            if (!pf || fseeko(pf, (off_t)at, SEEK_SET) || fread(want, 1, len, pf) != len || memcmp(want, pb.data, len)) { printf("FAIL data of %s\n", js); fails++; break; }
            if (!slices) { first = len; }
            lastn = len; slices++; at += len;
        }
        if (pf) { fclose(pf); }
        free(want);
        printf("tx 7 name=%s bytes=%" PRIu64 " slices=%u first=%u last=%u\n", o.files[i].name, sz, slices, first, lastn);
    }
    printf("rx 9\n"); glasses(&o, 9, NULL, t += 10); CHECK(o.st == OTA_INSTALL && sent_len == 0);
    ota_link_ready(&o, t += 60000); CHECK(last(&pb) && pb.type == 1); printf("tx 1\n");
    printf("served bytes=%" PRIu64 " slices=%" PRIu64 "\n", o.served, o.requests);
    free(m);
    return fails ? 1 : 0;
}

int main(int argc, char **argv)
{
    if (argc == 6 && !strcmp(argv[1], "replay")) { return replay(argv[2], argv[3], strtoull(argv[4], NULL, 10), argv[5]); }
    verbose = getenv("OTA_TEST_VERBOSE") != NULL;
    unit();
    sender();
    printf("ota core: %d failed\n", fails);
    return fails ? 1 : 0;
}
