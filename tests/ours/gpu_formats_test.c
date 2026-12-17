/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Unit tests for the GPU model's source formats and the unrendered-draw policy (host only).
 * Build and run: tests/ours/run-gpu-formats-test.sh. The test #includes hw/arm/miband_gpu.c so it can call the static blit and stream functions directly.
 * Expected values are
 * computed here by plain integer arithmetic or by gpu_formats_expect.py, not by calling the model. */
#include "gpu_test_host.h"
#include "../../hw/arm/miband_gpu_detect.h"
#ifndef GPU_MODEL_C
#define GPU_MODEL_C "../../hw/arm/miband_gpu.c"   /* the runner names a broken copy here */
#endif
#include GPU_MODEL_C
#include "gpu_formats_expect.h"   /* written by gpu_formats_expect.py */

#define TPSRAM_BASE 0x38000000u
#define TARGET_BASE 0x21000000u
static uint8_t psram[1 << 20], target_mem[1 << 20];
static uint8_t *mem_cb(void *o, uint32_t addr, size_t len, bool w)
{
    (void)o; (void)w;
    if (addr >= TPSRAM_BASE && addr - TPSRAM_BASE + len <= sizeof(psram)) { return psram + (addr - TPSRAM_BASE); }
    if (addr >= TARGET_BASE && addr - TARGET_BASE + len <= sizeof(target_mem)) { return target_mem + (addr - TARGET_BASE); }
    return NULL;
}

static int failures, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static MiBandGpu gpu;
static void reset_gpu(bool ack)
{
    miband_gpu_init(&gpu, NULL, 0, NULL, 0, ack, true);
    miband_gpu_set_bus(&gpu, 0x401f0000, 0x265, 0x2002, 0x420, 0, NULL, mem_cb);
    miband_gpu_connect_irq(&gpu, (qemu_irq)(uintptr_t)1);
    memset(psram, 0, sizeof(psram)); memset(target_mem, 0, sizeof(target_mem));
    irq_level = -1; irq_sets = 0;
}
/* common draw state: target BGR565 (a10=0x101) w x h at TARGET_BASE, stride = w*2; source at TPSRAM_BASE+0x1000; identity 1:1 texel map */
static void setup_draw(uint32_t tw, uint32_t th, uint32_t a25, uint32_t sw, uint32_t sh, uint32_t sstride, uint32_t pen)
{
    uint32_t *s = gpu.states;
    s[0xa10] = 0x101; s[0xa11] = TARGET_BASE; s[0xa12] = tw * 2; s[0xa13] = (th << 16) | tw;
    s[0xad1] = 0; s[0xa00] = 0xa101; s[0xa02] = pen;
    s[0xa18] = 0; s[0xa19] = 0; s[0xa1a] = 0x3f800000;                /* c0 c1 c2=1.0 */
    s[0xa1c] = 0x3f800000 ; /* x0 = 1.0 texel per pixel (the model multiplies by sw when texel coords are off, so use 1/sw below) */
    s[0xa1d] = 0; s[0xa1e] = 0; s[0xa1f] = 1; s[0xa20] = 0; s[0xa21] = 0x3f800000; s[0xa22] = 0;
    s[0xa25] = a25; s[0xa27] = 0; s[0xa29] = TPSRAM_BASE + 0x1000; s[0xa34] = 0;
    s[0xa2b] = sstride; s[0xa2d] = 0; s[0xa2f] = (sh << 16) | sw;
    /* texture matrix in UV units: u = (c0 + x0*x)*sw, so x0 = 1/sw for a 1:1 map */
    { float fx = 1.0f / sw, fy = 1.0f / sh; memcpy(&s[0xa1c], &fx, 4); memcpy(&s[0xa21], &fy, 4); }
}
static uint16_t px565(int x, int y, int stride_bytes) { return target_mem[y * stride_bytes + x * 2] | (target_mem[y * stride_bytes + x * 2 + 1] << 8); }
static uint16_t pack565(unsigned r, unsigned g, unsigned b) { return (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)); }
static int near565(uint16_t a, uint16_t b) /* within 1 level per channel */
{
    int dr = abs((a >> 11) - (b >> 11)), dg = abs(((a >> 5) & 63) - ((b >> 5) & 63)), db = abs((a & 31) - (b & 31));
    return dr <= 1 && dg <= 1 && db <= 1;
}

/* ---- format 0x01000100: 8-bit coverage mask, white pen, over black ---- */
static void test_fmt_01000100(void)
{
    uint8_t rect[8] = {0, 0, 0, 0, 4, 0, 4, 0}; /* x y w h = 0 0 4 4 */
    static const uint8_t cov[16] = {0, 0x77, 0xff, 0x40, 0x10, 0x20, 0x30, 0x80, 0x90, 0xa0, 0xb0, 0xc0, 0xd0, 0xe0, 0xf0, 0x08};
    int i;
    reset_gpu(false);
    memcpy(psram + 0x1000, cov, 16);
    setup_draw(8, 8, 0x01000100, 4, 4, 4, 0xffffffff);
    CHECK(gpu_blit_index8(&gpu, rect), "0x01000100 blit rejected (blit_why=%u mask=%#x)", gpu_blit_why_site, gpu_blit_why_mask);
    for (i = 0; i < 16; i++) {
        uint16_t got = px565(i % 4, i / 4, 16), want = pack565(cov[i], cov[i], cov[i]);
        CHECK(near565(got, want), "0x01000100 pixel %d: coverage %#x gave %#06x, want ~%#06x", i, cov[i], got, want);
    }
    CHECK(px565(5, 5, 16) == 0, "pixel outside the rectangle was written");
}
/* ---- format 0x01000105: opaque BGR565 point blit, with pen alpha 0xff and 0x80 ---- */
static void test_fmt_01000105(void)
{
    uint8_t rect[8] = {0, 0, 0, 0, 2, 0, 2, 0};
    uint16_t src = pack565(200, 100, 50); /* BGR565 as stored: B low, G, R high (the model's 0x105 read) */
    int i;
    reset_gpu(false);
    /* source texels use the model's own 565 packing for format 0x105: bits 0..4 B, 5..10 G, 11..15 R */
    for (i = 0; i < 4; i++) { memcpy(psram + 0x1000 + i * 2, &src, 2); }
    setup_draw(4, 4, 0x01000105, 2, 2, 4, 0xffffffff);
    CHECK(gpu_blit_index8(&gpu, rect), "0x01000105 blit rejected (blit_why=%u mask=%#x)", gpu_blit_why_site, gpu_blit_why_mask);
    CHECK(near565(px565(0, 0, 8), src) && near565(px565(1, 1, 8), src), "0x01000105 full alpha: got %#06x want ~%#06x", px565(0, 0, 8), src);
    reset_gpu(false);
    for (i = 0; i < 4; i++) { memcpy(psram + 0x1000 + i * 2, &src, 2); }
    setup_draw(4, 4, 0x01000105, 2, 2, 4, 0x80ffffff);
    CHECK(gpu_blit_index8(&gpu, rect), "0x01000105 faded blit rejected");
    {
        uint16_t got = px565(0, 0, 8), full = src;
        unsigned r = (got >> 11), fr = (full >> 11);
        CHECK(r > 0 && r < fr && (r * 2 + 2 >= fr && r * 2 <= fr + 2), "0x01000105 pen alpha 0x80 over black: red level %u, full %u (want about half)", r, fr);
    }
}
/* ---- format 0x01010105: BGR565, LINEAR field, scaled; uniform source must stay uniform, no edge bleed of black ---- */
static void test_fmt_01010105(void)
{
    uint8_t rect[8] = {1, 0, 1, 0, 6, 0, 6, 0}; /* x=1 y=1 w=6 h=6 : a scaled 4x4 source into a 6x6 rectangle */
    uint16_t src = pack565(120, 220, 40);
    int i, x, y;
    reset_gpu(false);
    for (i = 0; i < 16; i++) { memcpy(psram + 0x1000 + i * 2, &src, 2); }
    setup_draw(8, 8, 0x01010105, 4, 4, 8, 0xffffffff);
    /* scale 4/6: x0 = (1/sw) * 4/6 per pixel, offset so pixel 1 maps to texel 0: c0 = -1 * x0 */
    { float x0 = (1.0f / 4) * 4 / 6, c0 = -x0; memcpy(&gpu.states[0xa1c], &x0, 4); memcpy(&gpu.states[0xa21], &x0, 4); memcpy(&gpu.states[0xa18], &c0, 4); memcpy(&gpu.states[0xa19], &c0, 4); }
    CHECK(gpu_blit_index8(&gpu, rect), "0x01010105 blit rejected (blit_why=%u mask=%#x)", gpu_blit_why_site, gpu_blit_why_mask);
    /* interior pixels (the last row/column blend with the transparent border, the same edge rule as the existing 0x01020105 bilinear) must be uniform */
    for (y = 1; y < 6; y++) for (x = 1; x < 6; x++) {
        CHECK(near565(px565(x, y, 16), src), "0x01010105 scaled uniform source: pixel (%d,%d) = %#06x want ~%#06x", x, y, px565(x, y, 16), src);
    }
    CHECK(px565(0, 0, 16) == 0 && px565(7, 7, 16) == 0, "0x01010105 wrote outside its rectangle");
}
/* ---- unsupported format: must be reported loudly and counted ---- */
static void test_unsupported_is_counted(void)
{
    uint8_t rect[8] = {0, 0, 0, 0, 2, 0, 2, 0};
    unsigned before = gpu_unrend_total;
    reset_gpu(false);
    setup_draw(4, 4, 0x01000999, 2, 2, 4, 0xffffffff);
    CHECK(!gpu_blit_index8(&gpu, rect), "an unsupported source format was accepted");
    CHECK((gpu_blit_why_mask & 2) != 0, "unsupported format did not set the source-layout reason bit (mask %#x)", gpu_blit_why_mask);
    /* through a full command stream: SET regs + DRAW, then END */
    {
        uint32_t *c = (uint32_t *)(psram + 0x100);
        unsigned n = 0;
#define SET1(reg, val) do { c[n++] = (3u << 28) | (1u << 16) | (reg); c[n++] = (val); } while (0)
        SET1(0xa10, 0x101); SET1(0xa11, TARGET_BASE); SET1(0xa12, 8); SET1(0xa13, (4u << 16) | 4u); SET1(0xad1, 0); SET1(0xa00, 0xa101); SET1(0xa02, 0xffffffff);
        SET1(0xa1a, 0x3f800000); SET1(0xa25, 0x01000999); SET1(0xa27, 0); SET1(0xa29, TPSRAM_BASE + 0x1000); SET1(0xa2b, 4); SET1(0xa2f, (2u << 16) | 2u);
        c[n++] = (4u << 28) | 1u; c[n++] = 0; c[n++] = 0x00020002u << 0; c[n++] = 0x00020002u; /* DRAW one rect: first 8 bytes of rect data below */
        n -= 2; ((uint16_t *)&c[n])[0] = 0; ((uint16_t *)&c[n])[1] = 0; ((uint16_t *)&c[n])[2] = 2; ((uint16_t *)&c[n])[3] = 2; n += 2;
        c[n++] = 0; c[n++] = 0;                                            /* END */
        gpu.cmd_address = TPSRAM_BASE + 0x100; gpu.cmd_size = n / 2;
        CHECK(!gpu_run_command(&gpu), "gpu_run_command accepted a stream with an unsupported draw");
    }
    CHECK(gpu_unrend_total > before, "unrendered draw was not counted (total %u, before %u)", gpu_unrend_total, before);
}
/* ---- completion policy: ack_no_render raises the IRQ for an unrendered draw, the old policy withholds it ---- */
static void submit_unsupported(void)
{
    uint32_t *c = (uint32_t *)(psram + 0x100);
    unsigned n = 0;
    SET1(0xa10, 0x101); SET1(0xa11, TARGET_BASE); SET1(0xa12, 8); SET1(0xa13, (4u << 16) | 4u); SET1(0xad1, 0); SET1(0xa00, 0xa101); SET1(0xa02, 0xffffffff);
    SET1(0xa1a, 0x3f800000); SET1(0xa25, 0x01000999); SET1(0xa27, 0); SET1(0xa29, TPSRAM_BASE + 0x1000); SET1(0xa2b, 4); SET1(0xa2f, (2u << 16) | 2u);
    c[n++] = (4u << 28) | 1u; c[n++] = 0; ((uint16_t *)&c[n])[0] = 0; ((uint16_t *)&c[n])[1] = 0; ((uint16_t *)&c[n])[2] = 2; ((uint16_t *)&c[n])[3] = 2; n += 2;
    c[n++] = 0; c[n++] = 0;
    miband_gpu_write(&gpu, gpu.base + GPU_INTR_ENABLE, 4, 0xffffffffu);
    miband_gpu_write(&gpu, gpu.base + GPU_CMDBUF_ADDRESS, 4, TPSRAM_BASE + 0x100);
    miband_gpu_write(&gpu, gpu.base + GPU_CMDBUF_SIZE, 4, n / 2);
}
static void test_completion_policy(void)
{
    reset_gpu(true);
    submit_unsupported();
    CHECK(gpu.intr_status == 1 && gpu.acknowledged == 1, "ack policy: unrendered draw did not complete (status %u, acknowledged %u)", gpu.intr_status, gpu.acknowledged);
    reset_gpu(false);
    submit_unsupported();
    CHECK(gpu.intr_status == 0 && gpu.acknowledged == 0, "withhold policy: completion was raised (status %u)", gpu.intr_status);
}
/* ---- a supported draw still completes under both policies ---- */
static void test_supported_completes(void)
{
    int pol;
    for (pol = 0; pol < 2; pol++) {
        uint32_t *c;
        unsigned n = 0;
        reset_gpu(pol);
        c = (uint32_t *)(psram + 0x100);
        memset(psram + 0x1000, 0xff, 16);
        SET1(0xa10, 0x101); SET1(0xa11, TARGET_BASE); SET1(0xa12, 8); SET1(0xa13, (4u << 16) | 4u); SET1(0xad1, 0); SET1(0xa00, 0xa101); SET1(0xa02, 0xffffffff);
        SET1(0xa1a, 0x3f800000); SET1(0xa25, 0x01000100); SET1(0xa27, 0); SET1(0xa29, TPSRAM_BASE + 0x1000); SET1(0xa2b, 4); SET1(0xa2f, (2u << 16) | 2u);
        { float f = 0.5f; SET1(0xa1c, *(uint32_t *)&f); SET1(0xa21, *(uint32_t *)&f); }
        c[n++] = (4u << 28) | 1u; c[n++] = 0; ((uint16_t *)&c[n])[0] = 0; ((uint16_t *)&c[n])[1] = 0; ((uint16_t *)&c[n])[2] = 2; ((uint16_t *)&c[n])[3] = 2; n += 2;
        c[n++] = 0; c[n++] = 0;
        miband_gpu_write(&gpu, gpu.base + GPU_INTR_ENABLE, 4, 0xffffffffu);
        miband_gpu_write(&gpu, gpu.base + GPU_CMDBUF_ADDRESS, 4, TPSRAM_BASE + 0x100);
        miband_gpu_write(&gpu, gpu.base + GPU_CMDBUF_SIZE, 4, n / 2);
        CHECK(gpu.intr_status == 1 && gpu.acknowledged == 1, "policy %d: a supported 0x01000100 stream did not complete (status %u)", pol, gpu.intr_status);
        CHECK(px565(0, 0, 8) != 0, "policy %d: supported stream drew nothing", pol);
    }
}

/* ======== LINEAR pictures, A8 recolour, black translucent ramp (H96 to H99) ======== */
static void setf(unsigned reg, float value) { memcpy(&gpu.states[reg], &value, 4); }
/* BGRA8888 target (a10 = 0x103), so that expected values need no 565 rounding; filled with one colour */
static void target_8888(uint32_t tw, uint32_t th, uint32_t fill)
{
    unsigned i;
    gpu.states[0xa10] = 0x103; gpu.states[0xa12] = tw * 4; gpu.states[0xa13] = (th << 16) | tw;
    for (i = 0; i < tw * th; i++) { stl_le_p(target_mem + i * 4, fill); }
}
static uint32_t px8888(int x, int y, int tw) { return ldl_le_p(target_mem + (y * tw + x) * 4); }
/* Every new format is drawn twice: below 32 completions the model takes its per-pixel path, from 32 on its fast path. */
#define BOTH_PATHS(way) for (way = 0; way < 2; way++)
static const char *const way_name[2] = {"per-pixel", "fast"};
static void fresh(int way) { reset_gpu(false); gpu.acknowledged = way ? 32 : 0; }

/* ---- 0x01010700: INDEX_4, LINEAR. 4x2 picture, low nibble first, one texel per pixel, sampled half way between two texels.
 * Palette (ARGB): 1 = ff804020, 2 = ff008040, 0 = nothing. Row 0 = 1 2 2 0, row 1 = 2 1 0 1. By hand, row 0:
 *   x0: middle of 1 and 2 = ff406030. x1: 2 and 2 = ff008040. x2: 2 and 0 = 80004020, colour x 128/255 = 80002010.
 *   x3: 0 and the border = nothing. Row 1: x0 = ff406030; x1: 1 and 0 = 80402010, x 128/255 = 80201008; x2 the same;
 *   x3: 1 and the border, the same. The target is white, so each channel gets 255 - alpha on top. */
static void test_fmt_01010700(void)
{
    uint8_t rect[8] = {0, 0, 0, 0, 4, 0, 2, 0};
    static const uint32_t full[8] = {0xff406030, 0xff008040, 0x80002010, 0, 0xff406030, 0x80201008, 0x80201008, 0x80201008};
    /* pen alpha 0x75 = 117: alpha ff -> 75, 80 -> 59 (3b); colour of the filtered texel x that alpha / 255:
     * 40 60 30 -> 1d 2c 16; 00 80 40 -> 00 3b 1d; 00 40 20 -> 00 0f 07; 40 20 10 -> 0f 07 04 */
    static const uint32_t faded[8] = {0x751d2c16, 0x75003b1d, 0x3b000f07, 0, 0x751d2c16, 0x3b0f0704, 0x3b0f0704, 0x3b0f0704};
    int way, pass, i;
    BOTH_PATHS(way) for (pass = 0; pass < 2; pass++) {
        const uint32_t *want = pass ? faded : full;
        fresh(way);
        psram[0x1000] = 0x21; psram[0x1001] = 0x02; psram[0x1002] = 0x12; psram[0x1003] = 0x10;
        setup_draw(8, 8, 0x01010700, 4, 2, 2, pass ? 0x75ffffff : 0xffffffff);
        gpu.states[0xb01] = 0xff804020; gpu.states[0xb02] = 0xff008040;
        target_8888(6, 4, 0xffffffff);
        setf(0xa18, 0.5f / 4); setf(0xa19, 0.5f / 2);     /* u = x + 0.5 (half way), v = y + 0.5 (the middle of a row) */
        CHECK(gpu_blit_index8(&gpu, rect), "0x01010700 refused (blit_why=%u mask=%#x)", gpu_blit_why_site, gpu_blit_why_mask);
        for (i = 0; i < 8; i++) {
            uint32_t a = 255 - (want[i] >> 24), w = 0xff000000 | ((want[i] & 0xffffff) + a * 0x010101), got = px8888(i % 4, i / 4, 6);
            CHECK(got == w, "0x01010700 %s path, pen %s, pixel %d: %08x want %08x", way_name[way], pass ? "75" : "ff", i, got, w);
        }
        CHECK(px8888(4, 0, 6) == 0xffffffff && px8888(0, 2, 6) == 0xffffffff, "0x01010700 wrote outside its rectangle");
    }
    /* rectangle at (1,1) inside a 4x2 image: its texel 0 is the high nibble, and the tap right of it is border, not image */
    BOTH_PATHS(way) {
        uint8_t one[8] = {0, 0, 0, 0, 1, 0, 1, 0};
        fresh(way);
        psram[0x1002] = 0x12; psram[0x1003] = 0x22;       /* row 1 = 2 1 2 2 */
        setup_draw(8, 8, 0x01010700, 1, 1, 2, 0xffffffff);
        gpu.states[0xa2d] = 0x00010001; gpu.states[0xb01] = 0xff804020; gpu.states[0xb02] = 0xff008040;
        target_8888(2, 2, 0xff000000);
        setf(0xa18, 0.5f); setf(0xa19, 0.5f);
        CHECK(gpu_blit_index8(&gpu, one), "0x01010700 with an origin refused");
        CHECK(px8888(0, 0, 2) == 0xff201008, "0x01010700 origin, %s path: %08x want ff201008", way_name[way], px8888(0, 0, 2));
    }
}
/* ---- 0x01010107: BGRA8888, LINEAR. The texels hold colour x alpha (H99): white at alpha 80 is stored as 80808080 and gives 80 grey. ---- */
static void test_fmt_01010107(void)
{
    uint8_t rect[8] = {0, 0, 0, 0, 3, 0, 2, 0};
    static const uint32_t src[6] = {0x80808080, 0xff64c832, 0x00000000, 0xff204060, 0xff204060, 0xff204060};
    /* on a texel (u = x): ff64c832 stays; with pen fa = 250 colour and alpha x 250/255, once: 64 c8 32 -> 62 c4 31, 80 -> 7d */
    static const uint32_t full[6] = {0xff808080, 0xff64c832, 0xff000000, 0xff204060, 0xff204060, 0xff204060};
    static const uint32_t faded[6] = {0xff7d7d7d, 0xff62c431, 0xff000000, 0xff1f3f5e, 0xff1f3f5e, 0xff1f3f5e};
    int way, pass, i;
    BOTH_PATHS(way) for (pass = 0; pass < 2; pass++) {
        const uint32_t *want = pass ? faded : full;
        fresh(way);
        for (i = 0; i < 6; i++) { stl_le_p(psram + 0x1000 + i * 4, src[i]); }
        setup_draw(8, 8, 0x01010107, 3, 2, 12, pass ? 0xfaffffff : 0xffffffff);
        target_8888(4, 3, 0xff000000);
        /* 3 texels: 1/3 is not exact, so step in texels instead of fractions of the width */
        gpu.texture_texel_coordinates = true; setf(0xa18, 0.0f); setf(0xa19, 0.5f); setf(0xa1c, 1.0f); setf(0xa21, 1.0f);
        CHECK(gpu_blit_index8(&gpu, rect), "0x01010107 refused (blit_why=%u mask=%#x)", gpu_blit_why_site, gpu_blit_why_mask);
        for (i = 0; i < 6; i++) {
            uint32_t got = px8888(i % 3, i / 3, 4);
            CHECK(got == want[i], "0x01010107 %s path, pen %s, pixel %d: %08x want %08x", way_name[way], pass ? "fa" : "ff", i, got, want[i]);
        }
        CHECK(px8888(3, 0, 4) == 0xff000000 && px8888(0, 2, 4) == 0xff000000, "0x01010107 wrote outside its rectangle");
    }
}
/* ---- 0x01000107: BGRA8888, POINT, the same rule (H99). At pen alpha ff every texel comes out as stored: the edge texel 80808080
 * gives 80 over black. Over grey 40 = 64 the uncovered part is added, 64 x (255 - alpha) / 255:
 *   pen ff: 80 + 64 * 127/255 = a0; the half covered green 80004000 gives 20 60 20.
 *   pen 3c = 60: colour and alpha x 60/255, once: 80808080 -> 1e1e1e1e, + 64 * 225/255 = 56; 64 c8 32 -> 18 2f 0c,
 *   + 64 * 195/255 = 49 60 3d; 80004000 -> 1e000f00 -> 38 47 38. ---- */
static void test_fmt_01000107(void)
{
    uint8_t rect[8] = {0, 0, 0, 0, 4, 0, 1, 0};
    static const uint32_t src[4] = {0x80808080, 0xff64c832, 0x00000000, 0x80004000};
    static const struct { uint32_t pen, back, want[4]; } pass[3] = {
        {0xffffffff, 0xff000000, {0xff808080, 0xff64c832, 0xff000000, 0xff004000}},
        {0xffffffff, 0xff404040, {0xffa0a0a0, 0xff64c832, 0xff404040, 0xff206020}},
        {0x3cffffff, 0xff404040, {0xff565656, 0xff49603d, 0xff404040, 0xff384738}},
    };
    int way, i;
    unsigned k;
    BOTH_PATHS(way) for (k = 0; k < ARRAY_SIZE(pass); k++) {
        fresh(way);
        for (i = 0; i < 4; i++) { stl_le_p(psram + 0x1000 + i * 4, src[i]); }
        setup_draw(8, 8, 0x01000107, 4, 1, 16, pass[k].pen);
        target_8888(4, 1, pass[k].back); setf(0xa18, 0.5f / 4);
        CHECK(gpu_blit_index8(&gpu, rect), "0x01000107 refused (blit_why=%u mask=%#x)", gpu_blit_why_site, gpu_blit_why_mask);
        for (i = 0; i < 4; i++) {
            CHECK(px8888(i, 0, 4) == pass[k].want[i], "0x01000107 %s path, pen %08x over %08x, pixel %d: %08x want %08x", way_name[way], pass[k].pen, pass[k].back, i, px8888(i, 0, 4), pass[k].want[i]);
        }
    }
}
/* ---- a menu tile that fades: icon (0x01000700, straight palette) and label (0x01000107, stored scaled) go into one empty BGRA
 * layer with the pen alpha, then the layer goes to the screen with 0x01010107 at pen alpha ff. Both are green, the upper row
 * opaque, the lower row an edge at alpha 80. Over black the screen has to show the pen alpha itself, for icon and label alike:
 * upper row 255 x pen / 255, lower row 128 x pen / 255 (3c: 1e, ee: 77, ff: 80), in the layer and after the copy. ---- */
static void test_faded_tile(void)
{
    uint8_t left[8] = {0, 0, 0, 0, 2, 0, 2, 0}, right[8] = {2, 0, 0, 0, 2, 0, 2, 0}, all[8] = {0, 0, 0, 0, 4, 0, 2, 0};
    static const struct { uint32_t pen, row[2]; } pass[3] = {{0x3c, {0x3c, 0x1e}}, {0xee, {0xee, 0x77}}, {0xff, {0xff, 0x80}}};
    int way, i;
    unsigned k;
    BOTH_PATHS(way) for (k = 0; k < ARRAY_SIZE(pass); k++) {
        uint32_t pen = pass[k].pen << 24 | 0xffffff;
        fresh(way);
        target_8888(4, 2, 0);
        psram[0x1000] = 0x11; psram[0x1001] = 0x22;
        setup_draw(4, 2, 0x01000700, 2, 2, 1, pen); gpu.states[0xb01] = 0xff00ff00; gpu.states[0xb02] = 0x8000ff00; gpu.states[0xa10] = 0x103; gpu.states[0xa12] = 16;
        CHECK(gpu_blit_index8(&gpu, left), "faded tile: icon refused");
        for (i = 0; i < 4; i++) { stl_le_p(psram + 0x1000 + i * 4, i < 2 ? 0xff00ff00 : 0x80008000); }
        setup_draw(4, 2, 0x01000107, 2, 2, 8, pen); gpu.states[0xa10] = 0x103; gpu.states[0xa12] = 16; setf(0xa18, -1.0f);
        CHECK(gpu_blit_index8(&gpu, right), "faded tile: label refused");
        for (i = 0; i < 8; i++) {
            uint32_t v = pass[k].row[i / 4];
            CHECK(px8888(i % 4, i / 4, 4) == (v << 24 | v << 8), "faded tile, %s path, pen %02x, %s in the layer, pixel %d: %08x want %08x", way_name[way], pass[k].pen, i % 4 < 2 ? "icon" : "label", i, px8888(i % 4, i / 4, 4), v << 24 | v << 8);
        }
        memcpy(psram + 0x1000, target_mem, 32);
        setup_draw(4, 2, 0x01010107, 4, 2, 16, 0xffffffff); setf(0xa19, 0.25f);
        target_8888(4, 2, 0xff000000);
        CHECK(gpu_blit_index8(&gpu, all), "faded tile: copy refused");
        for (i = 0; i < 8; i++) {
            uint32_t v = 0xff000000 | pass[k].row[i / 4] << 8;
            CHECK(px8888(i % 4, i / 4, 4) == v, "faded tile, %s path, pen %02x, %s on the screen, pixel %d: %08x want %08x", way_name[way], pass[k].pen, i % 4 < 2 ? "icon" : "label", i, px8888(i % 4, i / 4, 4), v);
        }
    }
}
/* ---- the same two formats, scaled down and turned, against gpu_formats_expect.py ---- */
static void compare_case(const char *name, const uint32_t *st, const uint8_t *source, size_t bytes, unsigned stride, const uint32_t *palette, const uint32_t *want)
{
    unsigned w = st[5], h = st[6], rx = st[7], ry = st[8], rw = st[9], rh = st[10], x, y, c, n = 0, off = 0;
    uint8_t rect[8] = {rx, 0, ry, 0, rw, 0, rh, 0};
    int way;
    BOTH_PATHS(way) {
        fresh(way);
        memcpy(psram + 0x1000, source, bytes);
        setup_draw(8, 8, st[0], w, h, stride, st[11]);
        for (c = 0; palette && c < 16; c++) { gpu.states[0xb00 + c] = palette[c]; }
        target_8888(40, 40, st[12]);
        gpu.states[0xa18] = st[1]; gpu.states[0xa19] = st[2]; gpu.states[0xa1c] = st[3]; gpu.states[0xa21] = st[4];
        gpu.states[0xa20] = st[13]; gpu.states[0xa1d] = st[14];
        CHECK(gpu_blit_index8(&gpu, rect), "%s refused", name);
        for (y = 0; y < 40; y++) for (x = 0; x < 40; x++) {
            bool in = x >= rx && x < rx + rw && y >= ry && y < ry + rh;
            uint32_t got = px8888(x, y, 40), exp = in ? want[(y - ry) * rw + x - rx] : st[12];
            unsigned far = 0;
            for (c = 0; c < 32; c += 8) { far = MAX(far, (unsigned)abs((int)(got >> c & 255) - (int)(exp >> c & 255))); }
            n += in; off += far != 0;
            /* float against exact arithmetic: a value that lies on the edge between two steps may fall to either side */
            CHECK(far <= (in ? 1u : 0u), "%s, %s path, pixel (%u,%u): %08x want %08x", name, way_name[way], x, y, got, exp);
        }
    }
    CHECK(off * 100 <= n, "%s: %u of %u pixels are one step off the exact value", name, off, n);
}
static void test_linear_scaled(void)
{
    compare_case("icon 68x68 to 28x28", icon_states, icon_source, sizeof(icon_source), 34, icon_palette, icon_want);
    compare_case("icon 68x68 turned", ring_states, icon_source, sizeof(icon_source), 34, icon_palette, ring_want);
    compare_case("layer 32x12 to 28x11", layer_states, layer_source, sizeof(layer_source), 128, NULL, layer_want);
}
/* ---- paint mode 0xe101 (RECOLOR) on A8 0x01000102: pen colour x coverage ---- */
static void test_mode_e101(void)
{
    uint8_t rect[8] = {0, 0, 0, 0, 3, 0, 1, 0};
    static const uint32_t wrong[] = {0x01000100, 0x01010102, 0x01000900, 0x01000700, 0x01000107, 0x01010107, 0x01010700};
    unsigned i;
    int way;
    BOTH_PATHS(way) {
        fresh(way);
        psram[0x1000] = 0; psram[0x1001] = 128; psram[0x1002] = 255;
        /* black pen, alpha fe, on white 565: alpha 0 -> ffff; 128 * 254 / 255 = 127 -> 255 - 127 = 128 -> 8410; 254 -> 1 -> 0 */
        setup_draw(4, 2, 0x01000102, 3, 1, 3, 0xfe000000);
        gpu.states[0xa00] = 0xe101; setf(0xa18, 0.5f / 3);
        memset(target_mem, 0xff, 16);
        CHECK(gpu_blit_index8(&gpu, rect), "0xe101 refused (blit_why=%u mask=%#x)", gpu_blit_why_site, gpu_blit_why_mask);
        CHECK(px565(0, 0, 8) == 0xffff && px565(1, 0, 8) == 0x8410 && px565(2, 0, 8) == 0 && px565(3, 0, 8) == 0xffff,
              "0xe101 black pen, %s path: %04x %04x %04x %04x want ffff 8410 0000 ffff", way_name[way], px565(0, 0, 8), px565(1, 0, 8), px565(2, 0, 8), px565(3, 0, 8));
        /* coloured pen (ABGR fe204080 = red 80, green 40, blue 20) at full coverage on black: each x 254/255 -> 7f 40 20 */
        target_8888(4, 2, 0xff000000); gpu.states[0xa02] = 0xfe204080;
        CHECK(gpu_blit_index8(&gpu, rect), "0xe101 coloured pen refused");
        CHECK(px8888(2, 0, 4) == 0xff7f4020, "0xe101 coloured pen, %s path: %08x want ff7f4020", way_name[way], px8888(2, 0, 4));
    }
    for (i = 0; i < ARRAY_SIZE(wrong); i++) {
        reset_gpu(false); setup_draw(4, 2, wrong[i], 3, 1, 16, 0xfe000000); gpu.states[0xa00] = 0xe101; memset(target_mem, 0xff, 16);
        CHECK(!gpu_blit_index8(&gpu, rect) && px565(0, 0, 8) == 0xffff, "0xe101 on source %08x was painted: nothing is known about it", wrong[i]);
    }
}
/* ---- 0x01011107 on a path: 4x1 strip from an 8x1 ramp, two texels per pixel, sampled between two texels ---- */
static bool draw_ramp(const uint32_t *ramp, int way)
{
    static const int32_t strip[16] = {2, 0, 0, 4, 4, 0, 4, 4, 1, 4, 0, 1, 4, 0, 0, 0}; /* MOVE 0,0 LINE 4,0 4,1 0,1 0,0 END */
    unsigned i;
    fresh(way);
    for (i = 0; i < 8; i++) { stl_le_p(psram + 0x1000 + i * 4, ramp[i]); }
    setup_draw(4, 1, 0x01011107, 8, 1, 32, 0);
    target_8888(4, 1, 0);
    gpu.states[0xa00] = 0x10001102; gpu.states[0xa34] = 0x03200011; gpu.states[0xa39] = 0; gpu.states[0xa3a] = (1u << 16) | 4;
    setf(0xa18, 0.5f / 8); setf(0xa19, 0.5f); setf(0xa1c, 2.0f / 8); setf(0xa21, 1.0f);
    setf(0xa40, 1.0f); setf(0xa44, 1.0f);
    gpu.paint_reference = !way;       /* a path takes its per-pixel loop only when asked to */
    return gpu_draw_path(&gpu, (const uint8_t *)strip, sizeof(strip));
}
static void test_black_ramp(void)
{
    uint32_t ramp[8], want[4];        /* black, alpha f0 d0 ... 10; each pixel is the middle of two texels: e0 a0 60 20 */
    int way, i;
    for (i = 0; i < 8; i++) { ramp[i] = (0xf0u - 0x20u * i) << 24; }
    for (i = 0; i < 4; i++) { want[i] = (0xe0u - 0x40u * i) << 24; }
    BOTH_PATHS(way) {
        CHECK(draw_ramp(ramp, way), "black translucent ramp refused");
        for (i = 0; i < 4; i++) { CHECK(px8888(i, 0, 4) == want[i], "black ramp, %s path, pixel %d: %08x want %08x", way_name[way], i, px8888(i, 0, 4), want[i]); }
        ramp[3] |= 1;                 /* one translucent texel with colour */
        CHECK(!draw_ramp(ramp, way) && px8888(0, 0, 4) == 0, "a coloured translucent ramp was painted");
        ramp[3] = 0xffffffff;         /* one opaque white texel between black translucent ones */
        CHECK(!draw_ramp(ramp, way) && px8888(0, 0, 4) == 0, "a ramp that mixes white and translucent black was painted");
        ramp[3] = (0xf0u - 0x20u * 3) << 24;
    }
}
/* ---- what stays unknown stays refused: the new formats with another mode, filter or border; as a path pattern too ---- */
static void test_still_refused(void)
{
    uint8_t rect[8] = {0, 0, 0, 0, 2, 0, 2, 0};
    static const uint32_t format[] = {0x01010700, 0x01010107}, mode[] = {0x10002101, 0x10001101, 0x10001001, 0xe101, 0x2101, 0xb101, 0xa401};
    static const uint32_t other[] = {0x01020700, 0x01011700, 0x01030107, 0x01010900, 0x01010100, 0x00010107, 0x01010600};
    unsigned i, k;
    for (i = 0; i < 2; i++) {
        for (k = 0; k < ARRAY_SIZE(mode); k++) {
            reset_gpu(false); setup_draw(4, 4, format[i], 2, 2, 8, 0xffffffff); gpu.states[0xa00] = mode[k];
            CHECK(!gpu_blit_index8(&gpu, rect), "%08x with mode %08x was painted", format[i], mode[k]);
        }
        reset_gpu(false); setup_draw(4, 4, format[i], 2, 2, 8, 0xffffffff); gpu.states[0xa27] = 0xff0000ff;
        CHECK(!gpu_blit_index8(&gpu, rect), "%08x with a coloured border was painted", format[i]);
        reset_gpu(false); setup_draw(4, 4, format[i], 2, 2, i ? 7 : 0, 0xffffffff);
        CHECK(!gpu_blit_index8(&gpu, rect), "%08x with a stride below its width was painted", format[i]);
        { uint32_t ramp[8] = {0}; draw_ramp(ramp, 1); gpu.states[0xa25] = format[i];
          CHECK(!gpu_draw_path(&gpu, psram + 0x4000, 64), "%08x as a path pattern was painted", format[i]); }
    }
    for (k = 0; k < ARRAY_SIZE(other); k++) {
        reset_gpu(false); setup_draw(4, 4, other[k], 2, 2, 8, 0xffffffff);
        CHECK(!gpu_blit_index8(&gpu, rect), "format %08x was painted: nothing is known about it", other[k]);
    }
}
/* ---- a whole icon command: palette load, states, rectangle. It completes and is not reported as unpainted ---- */
static void submit_icon(uint32_t a25)
{
    uint32_t *c = (uint32_t *)(psram + 0x100);
    unsigned n = 0, i;
    reset_gpu(false); memset(psram + 0x1000, 0x11, 8);
    c[n++] = (3u << 28) | (16u << 16) | 0xb00; for (i = 0; i < 16; i++) { c[n++] = i == 1 ? 0xff30c050 : 0; } c[n++] = 0;
    SET1(0xa10, 0x101); SET1(0xa11, TARGET_BASE); SET1(0xa12, 8); SET1(0xa13, (4u << 16) | 4u); SET1(0xad1, 0); SET1(0xa00, 0xa101); SET1(0xa02, 0xffffffff);
    SET1(0xa19, 0x3e800000); SET1(0xa1a, 0x3f800000); SET1(0xa1c, 0x3f000000); SET1(0xa21, 0x3f000000);
    SET1(0xa25, a25); SET1(0xa27, 0); SET1(0xa29, TPSRAM_BASE + 0x1000); SET1(0xa2b, 4); SET1(0xa2d, 0); SET1(0xa2f, (2u << 16) | 2u);
    c[n++] = (4u << 28) | 1u; c[n++] = 0; ((uint16_t *)&c[n])[0] = 0; ((uint16_t *)&c[n])[1] = 0; ((uint16_t *)&c[n])[2] = 2; ((uint16_t *)&c[n])[3] = 2; n += 2;
    c[n++] = 0; c[n++] = 0;
    miband_gpu_write(&gpu, gpu.base + GPU_INTR_ENABLE, 4, 0xffffffffu);
    miband_gpu_write(&gpu, gpu.base + GPU_CMDBUF_ADDRESS, 4, TPSRAM_BASE + 0x100);
    miband_gpu_write(&gpu, gpu.base + GPU_CMDBUF_SIZE, 4, n / 2);
}
static void test_icon_command(void)
{
    unsigned lines = log_unrendered;
    submit_icon(0x01010700);
    CHECK(gpu.intr_status == 1 && log_unrendered == lines, "the icon command did not complete, or was reported as unpainted");
    CHECK(px565(0, 0, 8) == pack565(0x30, 0xc0, 0x50), "icon command: pixel %04x want %04x", px565(0, 0, 8), pack565(0x30, 0xc0, 0x50));
    submit_icon(0x01020700);          /* the same with the other filter: unknown, so withheld and loud */
    CHECK(gpu.intr_status == 0 && log_unrendered == lines + 1, "an unknown icon format completed, or was not reported");
    CHECK(log_assumed == 4, "%u gpu-assumed lines, want one for each of H96 to H99", log_assumed);
}

int main(void)
{
    test_fmt_01000100();
    test_fmt_01000105();
    test_fmt_01010105();
    test_unsupported_is_counted();
    test_completion_policy();
    test_supported_completes();
    test_fmt_01000107();
    CHECK(log_assumed == 0, "a format painted before H96..H99 wrote a gpu-assumed line");
    test_fmt_01010700();
    test_fmt_01010107();
    test_faded_tile();
    test_linear_scaled();
    test_mode_e101();
    test_black_ramp();
    test_still_refused();
    test_icon_command();
    printf("gpu_formats_test: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
