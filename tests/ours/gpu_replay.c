/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Runs recorded command buffers (OURS_GPU_STREAM_DIR: stream-NNNNN-<address>-<bytes>.bin) through two builds of the GPU model
 * and compares what they write. The recordings hold no picture memory, so both sides start from the same made-up memory: this
 * shows that the two models agree, not that a picture is right. After a command that the first (old) model refused, the second
 * side is set back to the first, as the old model dropped the rest of that command.
 * usage: gpu_replay OLD.dylib NEW.dylib noise|opaque fast|per-pixel FILE...     (file names in order)
 *        gpu_replay OLD.dylib NEW.dylib draws FOLDER...                        (draw-NNN folders of the draw dump, MIBAND_AGGRESSIVE_DUMP_DIR)
 * GPU_REPLAY_EXPECT=a25/a00[,a25/a00...] (8 hex digits each) names draws whose pixels are meant to change: a command with such a draw
 * may differ in its target, is counted on its own and listed, and the second side is set back after it. The result (painted or
 * not) and the states have to stay the same there too.
 * exit 0 = no command that the old model paints differs, but for the named ones */
#include <dlfcn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PSRAM (64u << 20)
#define RAM (64u << 20)
typedef struct Side {
    uint8_t *mem;
    void (*init)(uint8_t *(*)(void *, uint32_t, size_t, bool), void *, bool);
    bool (*command)(uint32_t, uint32_t);
    bool (*draw)(const uint8_t *, size_t, bool);
    uint32_t *states;
    size_t nstates;
    unsigned (*unrendered)(void);
} Side;
static Side side[2];
static struct { size_t at, len; } wrote[4096];   /* the target areas of this command, both sides */
static unsigned nwrote;
static bool too_many;

static long place(uint32_t a, size_t len)
{
    if (a >= 0x38000000u && a < 0x40000000u) { a &= PSRAM - 1; return len <= PSRAM - a ? (long)a : -1; }
    if (a >= 0x20000000u && a < 0x20000000u + RAM) { a -= 0x20000000u; return len <= RAM - a ? (long)(PSRAM + a) : -1; }
    return -1;
}
static uint8_t *memory(void *opaque, uint32_t a, size_t len, bool write)
{
    long at = place(a, len);
    if (at < 0) { return NULL; }
    if (write) {
        unsigned i;
        for (i = 0; i < nwrote && !(wrote[i].at == (size_t)at && wrote[i].len >= len); i++) { }
        if (i == nwrote) { if (nwrote == 4096) { too_many = true; } else { wrote[nwrote].at = at; wrote[nwrote++].len = len; } }
    }
    return ((Side *)opaque)->mem + at;
}
static void load(Side *s, const char *lib)
{
    void *h = dlopen(lib, RTLD_NOW | RTLD_LOCAL);
    uint32_t *(*states)(size_t *);
    if (!h) { fprintf(stderr, "%s\n", dlerror()); exit(2); }
    s->init = dlsym(h, "replay_init"); s->command = dlsym(h, "replay_command"); s->draw = dlsym(h, "replay_draw");
    s->unrendered = dlsym(h, "replay_unrendered"); states = dlsym(h, "replay_states");
    s->states = states(&s->nstates); s->mem = malloc(PSRAM + RAM);
}
static void fill(const char *how)
{
    uint32_t x = 0x2545f491u; size_t i;
    for (i = 0; i < PSRAM + RAM; i += 4) {
        uint32_t v; x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        v = !strcmp(how, "opaque") ? x | 0xff000000u : x;
        memcpy(side[0].mem + i, &v, 4);
    }
    memcpy(side[1].mem, side[0].mem, PSRAM + RAM);
}
static uint8_t *slurp(const char *dir, const char *name, size_t *len)
{
    char p[2048]; FILE *f; uint8_t *b;
    snprintf(p, sizeof(p), "%s%s%s", dir, *name ? "/" : "", name);
    if (!(f = fopen(p, "rb"))) { *len = 0; return NULL; }
    fseek(f, 0, SEEK_END); *len = ftell(f); rewind(f); b = malloc(*len + 1);
    if (fread(b, 1, *len, f) != *len) { exit(2); }
    fclose(f); return b;
}
static bool same(void)
{
    unsigned i;
    for (i = 0; i < nwrote; i++) { if (memcmp(side[0].mem + wrote[i].at, side[1].mem + wrote[i].at, wrote[i].len)) { return false; } }
    return true;
}
/* does a named draw occur in this command? before: the states it starts with */
static bool expected(const uint8_t *b, size_t len, const uint32_t *before, bool *others)
{
    const char *list = getenv("GPU_REPLAY_EXPECT"); uint32_t a25 = before[0xa25], a00 = before[0xa00], w[2]; size_t o = 0; bool hit = false; *others = false;
    while (list && o + 8 <= len) {
        memcpy(w, b + o, 8);
        if (w[0] >> 28 == 3) {
            uint32_t n = w[0] >> 16 & 0xfff, r = w[0] & 0xffff, i, v;
            for (i = 0; i < n && o + 8 + i * 4 <= len; i++) { memcpy(&v, b + o + 4 + i * 4, 4); if (r + i == 0xa25) { a25 = v; } if (r + i == 0xa00) { a00 = v; } }
            o += (n + 2) / 2 * 8;
        } else if (w[0] >> 28 == 4) {
            char name[32]; bool named;
            snprintf(name, sizeof(name), "%08x/%08x", a25, a00); named = (w[0] & 0xfffffff) == 1 && strstr(list, name);
            hit |= named; *others |= !named; o += ((size_t)(w[0] & 0xfffffff) + 1) * 8;
        } else if (w[0] >> 28 == 0) { break; } else { o += 8; }
    }
    return hit;
}
int main(int argc, char **argv)
{
    unsigned meant = 0, mixed = 0;
    unsigned painted = 0, differ = 0, refused = 0, now = 0, changed = 0; int i, k;
    if (argc < 5) { return 2; }
    load(&side[0], argv[1]); load(&side[1], argv[2]);
    if (!strcmp(argv[3], "draws")) {
        for (i = 4; i < argc; i++) {
            size_t ns, nd, nt, np; bool ok[2];
            uint8_t *st = slurp(argv[i], "states-le.bin", &ns), *d = slurp(argv[i], "draw.bin", &nd);
            uint8_t *src = slurp(argv[i], "source.bin", &np), *t = slurp(argv[i], "target-before.bin", &nt);
            uint32_t *s = (uint32_t *)st; long ts, tt;
            fill("noise"); nwrote = 0;
            if (!st || !d || !t || ns != side[0].nstates * 4 || (tt = place(s[0xa11], nt)) < 0) { printf("skipped %s\n", argv[i]); continue; }
            ts = src ? place(s[0xa29], np) : 0;
            for (k = 0; k < 2; k++) {
                side[k].init(memory, &side[k], false); memcpy(side[k].states, st, ns);
                if (src && ts >= 0) { memcpy(side[k].mem + ts, src, np); }
                memcpy(side[k].mem + tt, t, nt);
                ok[k] = side[k].draw(d, nd, nd == 8);
            }
            printf("draw a25=%08x a00=%08x a10=%08x old %s new %s: %s\n", s[0xa25], s[0xa00], s[0xa10], ok[0] ? "painted" : "refused", ok[1] ? "painted" : "refused",
                   same() ? "same pixels" : "pixels differ");
            if (ok[0]) {
                char name[32]; snprintf(name, sizeof(name), "%08x/%08x", s[0xa25], s[0xa00]);
                painted++; changed += nwrote != 0;
                if (ok[1] && !same() && getenv("GPU_REPLAY_EXPECT") && strstr(getenv("GPU_REPLAY_EXPECT"), name)) { meant++; } else { differ += !ok[1] || !same(); }
            } else { refused++; now += ok[1]; }
            if (getenv("GPU_REPLAY_OUT")) {
                char p[2048]; FILE *f; snprintf(p, sizeof(p), "%s/%02d-%08x-%08x.bin", getenv("GPU_REPLAY_OUT"), i - 4, s[0xa25], s[0xa00]);
                if ((f = fopen(p, "wb"))) { fwrite(side[1].mem + tt, 1, nt, f); fclose(f); }
            }
        }
    } else {
        for (k = 0; k < 2; k++) { side[k].init(memory, &side[k], !strcmp(argv[4], "per-pixel")); }
        fill(argv[3]);
        for (i = 5; i < argc; i++) {
            size_t len; unsigned seq, addr, bytes; bool ok[2], named, others; long at;
            const char *base = strrchr(argv[i], '/'); uint8_t *b = slurp(argv[i], "", &len);
            if (!b || sscanf(base ? base + 1 : argv[i], "stream-%u-%x-%u.bin", &seq, &addr, &bytes) != 3 || bytes != len || (at = place(addr, len)) < 0) { printf("skipped %s\n", argv[i]); continue; }
            nwrote = 0; too_many = false; named = expected(b, len, side[0].states, &others);
            for (k = 0; k < 2; k++) { memcpy(side[k].mem + at, b, len); ok[k] = side[k].command(addr, len); }
            free(b);
            if (too_many) { printf("too many target areas in %s\n", argv[i]); differ++; }
            if (ok[0]) {
                painted++; changed += nwrote != 0;
                if (!ok[1] || memcmp(side[0].states, side[1].states, side[0].nstates * 4)) { differ++; printf("DIFFERS %s\n", base ? base + 1 : argv[i]); }
                else if (!same()) {
                    unsigned n;
                    if (!named) { differ++; printf("DIFFERS %s\n", base ? base + 1 : argv[i]); continue; }
                    meant++; mixed += others;
                    printf("meant to differ: a25=%08x a10=%08x source %ux%u pen alpha %02x%s\n", side[0].states[0xa25], side[0].states[0xa10],
                           side[0].states[0xa2f] & 0xffff, side[0].states[0xa2f] >> 16, side[0].states[0xa02] >> 24, others ? ", with other draws in the command" : "");
                    for (n = 0; n < nwrote; n++) { memcpy(side[1].mem + wrote[n].at, side[0].mem + wrote[n].at, wrote[n].len); }
                }
            } else {
                unsigned n;
                refused++; now += ok[1];
                printf("refused before: a25=%08x a00=%08x a10=%08x now %s\n", side[0].states[0xa25], side[0].states[0xa00], side[0].states[0xa10], ok[1] ? "painted" : "refused");
                for (n = 0; n < nwrote; n++) { memcpy(side[1].mem + wrote[n].at, side[0].mem + wrote[n].at, wrote[n].len); }
                memcpy(side[1].states, side[0].states, side[0].nstates * 4);
            }
        }
    }
    printf("total: painted by the old model %u (%u with a target), of them different %u; refused by the old model %u, of them painted now %u\n", painted, changed, differ, refused, now);
    if (getenv("GPU_REPLAY_EXPECT")) { printf("total: meant to differ and does %u, of them with other draws in the command %u\n", meant, mixed); }
    return differ != 0;
}
