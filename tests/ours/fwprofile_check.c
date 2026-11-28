/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Reads a profile file with the emulator's own parser (hw/arm/ours_fwprofile_core.h) and prints one line:
 *   ok keys=N placeholders=M [names]      or      error: <message>
 * Used by tests/image/test_profile_c.py to prove that what the image builder writes is accepted by the real reader. */
#include "ours_fwprofile_core.h"

int main(int argc, char **argv)
{
    static FwpSet set;
    static char buf[64 * 1024 + 1];
    char err[160], names[64 * 48 + 1];   /* room for every name: at most 64 keys of at most 47 characters and a comma */
    FILE *f;
    size_t n;

    if (argc != 2 || !(f = fopen(argv[1], "rb"))) {
        printf("error: cannot open the file\n");
        return 2;
    }
    n = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    if (n > 64 * 1024) {
        printf("error: larger than 64 KiB\n");
        return 1;
    }
    if (fwp_parse(&set, buf, n, err, sizeof(err)) < 0) {
        printf("error: %s\n", err);
        return 1;
    }
    {
        int count = fwp_count_placeholders(&set, names, sizeof(names));

        printf("ok keys=%d placeholders=%d %s\n", set.n, count, names);
    }
    return 0;
}
