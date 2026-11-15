/* S5 (EMU-ONLY, host-only, reached only from the S4 save/load key code, i.e. only with OURS_S4 set): the CODE IDENTITY of the
 * emulator executable, as a header with no QEMU include (libc plus s4_guard.h's sha256), so that a standalone host probe can compile the very same code.  SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Why it exists: the snapshot key (s4_guard.h s4g_build_key) named the images, the command line, the environment and the generated
 * table hash, but nothing that identifies the emulator CODE.  A snapshot saved by an older binary therefore loaded silently under a
 * newer one (an earlier change of the IMU placeholder left the old key matching).
 *
 * What the value is: sha256 over, for every section of the Mach-O executable in load-command order, the text "<segment>,<section>,
 * <hex address>,<decimal size>\n" followed by the section's file bytes (none for a zerofill section, file offset 0).  It is taken from the FILE of the
 * running executable (the __DATA sections change while the process runs and carry load-address-slid pointers in memory, the file
 * bytes do not), and the caller checks that the file's __TEXT,__text equals the running image's before trusting it.
 *
 * Same value for two builds of the same source in the same layout (another build directory, another link time, another LC_UUID,
 * another ad hoc signature, another debug map: none of those is a section).  Different value when any section byte or address differs,
 * which is every change of code, of an initialised variable or table, and of the link layout.  A layout change without a logic change
 * also changes it: the safe direction (a snapshot is refused, never wrongly accepted).
 *
 * What it does NOT cover (stated here so nobody reads more into the key than it holds):
 *   - data FILES the emulator reads: the images, the NAND image and the like are named by their own img.* keys, not by this value;
 *   - HOST state: the macOS version, the dynamic libraries the executable links (glib, pixman, ...), the CPU, the clock;
 *   - the guest-visible effect of a change that moves nothing in any section (none exists: a code or data change moves a byte);
 *   - the debug map, LC_UUID, the signature, the symbol table (kept out on purpose, they differ between same-source builds).
 */
#ifndef S4_CODEID_H
#define S4_CODEID_H

#include "s4_guard.h"

#define S4C_MH_MAGIC_64   0xfeedfacfu
#define S4C_LC_SEGMENT_64 0x19u

static inline uint32_t s4c_rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t s4c_rd64(const uint8_t *p)
{
    return (uint64_t)s4c_rd32(p) | ((uint64_t)s4c_rd32(p + 4) << 32);
}

/* A 16-byte segment or section name field (not necessarily NUL terminated) as a C string. */
static inline void s4c_name(const uint8_t *p, char out[17])
{
    memcpy(out, p, 16);
    out[16] = 0;
}

/* Hash the sections of a thin 64-bit little-endian Mach-O image held in memory (b, n bytes).  id: the code identity (64 hex);
 * text: sha256 of the bytes of __TEXT,__text alone (64 hex), for the caller's cross-check against the running image.
 * Refuses (false + message) anything that is not such an image or whose load commands or sections run past the buffer. */
static inline bool s4c_macho_hash(const uint8_t *b, size_t n, char id[65], char text[65], char *err, size_t en)
{
    S4Sha all, txt;
    uint32_t ncmds, sizeofcmds;
    size_t off = 32;
    bool have_text = false;

    if (n < 32 || s4c_rd32(b) != S4C_MH_MAGIC_64) {
        snprintf(err, en, "not a thin 64-bit Mach-O executable (magic 0x%08x)", n >= 4 ? s4c_rd32(b) : 0);
        return false;
    }
    ncmds = s4c_rd32(b + 16);
    sizeofcmds = s4c_rd32(b + 20);
    if (sizeofcmds > n - 32) {
        snprintf(err, en, "load commands run past the end of the file");
        return false;
    }
    s4g_sha_init(&all);
    s4g_sha_init(&txt);
    for (uint32_t c = 0; c < ncmds; c++) {
        uint32_t cmd, size;

        if (off + 8 > 32 + (size_t)sizeofcmds) {
            snprintf(err, en, "load command %u runs past the load-command area", c);
            return false;
        }
        cmd = s4c_rd32(b + off);
        size = s4c_rd32(b + off + 4);
        if (size < 8 || size > 32 + (size_t)sizeofcmds - off) {
            snprintf(err, en, "load command %u has a bad size %u", c, size);
            return false;
        }
        if (cmd == S4C_LC_SEGMENT_64) {
            uint32_t nsects;
            size_t so = off + 72;

            if (size < 72) {
                snprintf(err, en, "segment command %u is too short", c);
                return false;
            }
            nsects = s4c_rd32(b + off + 64);
            if ((uint64_t)nsects * 80 > size - 72) {
                snprintf(err, en, "segment command %u: %u sections do not fit in its %u bytes", c, nsects, size);
                return false;
            }
            for (uint32_t i = 0; i < nsects; i++, so += 80) {
                char sn[17], sg[17], hd[96];
                uint64_t addr = s4c_rd64(b + so + 32), ssize = s4c_rd64(b + so + 40);
                uint32_t soff = s4c_rd32(b + so + 48);
                int hl;

                s4c_name(b + so, sn);
                s4c_name(b + so + 16, sg);
                hl = snprintf(hd, sizeof(hd), "%s,%s,%llx,%llu\n", sg, sn, (unsigned long long)addr, (unsigned long long)ssize);
                s4g_sha_update(&all, hd, (size_t)hl);
                if (soff) {
                    if ((uint64_t)soff > n || ssize > n - soff) {
                        snprintf(err, en, "section %s,%s runs past the end of the file", sg, sn);
                        return false;
                    }
                    s4g_sha_update(&all, b + soff, (size_t)ssize);
                    if (!strcmp(sg, "__TEXT") && !strcmp(sn, "__text")) {
                        s4g_sha_update(&txt, b + soff, (size_t)ssize);
                        have_text = true;
                    }
                }
            }
        }
        off += size;
    }
    if (!have_text) {
        snprintf(err, en, "no __TEXT,__text section with file bytes");
        return false;
    }
    {
        uint8_t d[32];

        s4g_sha_final(&all, d);
        s4g_hex(d, 32, id);
        s4g_sha_final(&txt, d);
        s4g_hex(d, 32, text);
    }
    return true;
}

/* Read a whole file and hash it as above. */
static inline bool s4c_file_id(const char *path, char id[65], char text[65], char *err, size_t en)
{
    FILE *f = fopen(path, "rb");
    uint8_t *buf;
    long len;
    bool ok;

    if (!f) {
        snprintf(err, en, "cannot open the executable %s", path);
        return false;
    }
    if (fseek(f, 0, SEEK_END) || (len = ftell(f)) <= 0 || fseek(f, 0, SEEK_SET)) {
        fclose(f);
        snprintf(err, en, "cannot size the executable %s", path);
        return false;
    }
    buf = malloc((size_t)len);
    if (!buf || fread(buf, 1, (size_t)len, f) != (size_t)len) {
        free(buf);
        fclose(f);
        snprintf(err, en, "cannot read the executable %s", path);
        return false;
    }
    fclose(f);
    ok = s4c_macho_hash(buf, (size_t)len, id, text, err, en);
    free(buf);
    return ok;
}

#endif /* S4_CODEID_H */
