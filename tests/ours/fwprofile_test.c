/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Host test of hw/arm/ours_fwprofile_core.h (libc only).  Synthetic profiles only.
 * Build and run: tests/ours/run-fwprofile-test.sh */
#include "ours_fwprofile_core.h"

static int fails;

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static int same(const char *a, const char *b)
{
    return strcmp(a, b) == 0;
}

static int parse(FwpSet *s, const char *t, char *err)
{
    return fwp_parse(s, t, strlen(t), err, 160);
}

int main(void)
{
    static FwpSet s;
    char err[160];
    const FwpEntry *e;

    CHECK(parse(&s, "{}", err) == 0 && s.n == 0);
    CHECK(parse(&s, " { \"a.b\" : 5 , \"c-d\" : \"0x10\" , \"e_f\" : [1, \"0xff\", 3] } ", err) == 0 && s.n == 3);
    e = fwp_find(&s, "a.b"); CHECK(e && e->n == 1 && e->v[0] == 5 && !e->is_str);
    e = fwp_find(&s, "c-d"); CHECK(e && e->n == 1 && e->v[0] == 16);
    e = fwp_find(&s, "e_f"); CHECK(e && e->n == 3 && e->v[1] == 255 && e->v[2] == 3);
    CHECK(fwp_find(&s, "nope") == NULL);
    CHECK(parse(&s, "{\"s\":\"hello\"}", err) == 0);
    e = fwp_find(&s, "s"); CHECK(e && e->is_str && e->n == 0 && !strcmp(e->s, "hello"));
    CHECK(parse(&s, "{\"v\":\"0xffffffffffffffff\"}", err) == 0 && fwp_find(&s, "v")->v[0] == UINT64_MAX);
    CHECK(parse(&s, "{\"v\":\"0x10000000000000000\"}", err) == 0 && fwp_find(&s, "v")->is_str);   /* overflow: not a number */
    CHECK(parse(&s, "{\"v\":18446744073709551616}", err) < 0);
    CHECK(parse(&s, "{\"a\":1,\"a\":2}", err) < 0 && strstr(err, "duplicate"));
    CHECK(parse(&s, "{\"A\":1}", err) < 0);                       /* upper case key */
    CHECK(parse(&s, "{\"a\":-1}", err) < 0);
    CHECK(parse(&s, "{\"a\":1.5}", err) < 0);
    CHECK(parse(&s, "{\"a\":true}", err) < 0);
    CHECK(parse(&s, "{\"a\":{\"b\":1}}", err) < 0);
    CHECK(parse(&s, "{\"a\":[[1]]}", err) < 0);
    CHECK(parse(&s, "{\"a\":[\"x\"]}", err) < 0);                  /* array element that is not a number */
    CHECK(parse(&s, "{\"a\":[1,]}", err) < 0);
    CHECK(parse(&s, "{\"a\":1,}", err) < 0);
    CHECK(parse(&s, "{\"a\":1} x", err) < 0);
    CHECK(parse(&s, "{\"a\":1", err) < 0);
    CHECK(parse(&s, "[1]", err) < 0);
    CHECK(parse(&s, "", err) < 0);
    CHECK(parse(&s, "{\"a\":\"x\\ny\"}", err) < 0);                /* escape */
    CHECK(parse(&s, "{\"\":1}", err) < 0);                         /* empty key */
    CHECK(parse(&s, "{\"a\":[1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16]}", err) == 0 && fwp_find(&s, "a")->n == 16);
    CHECK(parse(&s, "{\"a\":[1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17]}", err) < 0 && strstr(err, "too many values"));
    {   /* 65 keys */
        char big[4096]; size_t n = 0;
        n += snprintf(big + n, sizeof(big) - n, "{");
        for (int i = 0; i < 65; i++) { n += snprintf(big + n, sizeof(big) - n, "%s\"k%d\":%d", i ? "," : "", i, i); }
        snprintf(big + n, sizeof(big) - n, "}");
        CHECK(parse(&s, big, err) < 0 && strstr(err, "too many keys"));
    }
    CHECK(parse(&s, "{\"a\":\"0x\"}", err) == 0 && fwp_find(&s, "a")->is_str);
    CHECK(parse(&s, "{\"a\":\"12\"}", err) == 0 && fwp_find(&s, "a")->v[0] == 12);
    {   /* the template's marker */
        char names[64];
        uint64_t pr[4][2];
        int n;

        CHECK(parse(&s, "{\"a.x\":\"FILL-IN\",\"b.y\":5,\"c.z\":\"fill-in\",\"d.w\":\"FILL-IN\"}", err) == 0);
        CHECK(fwp_is_placeholder(fwp_find(&s, "a.x")));
        CHECK(!fwp_is_placeholder(fwp_find(&s, "b.y")));       /* a number */
        CHECK(!fwp_is_placeholder(fwp_find(&s, "c.z")));       /* another string */
        CHECK(!fwp_is_placeholder(fwp_find(&s, "nope")));
        CHECK(fwp_count_placeholders(&s, names, sizeof(names)) == 2 && same(names, "a.x,d.w"));
        CHECK(fwp_count_placeholders(&s, names, 6) == 2 && !strcmp(names, "a.x"));   /* names cut to the buffer */
        CHECK(fwp_count_placeholders(&s, names, 0) == 2);
        CHECK(parse(&s, "{\"a\":1}", err) == 0 && fwp_count_placeholders(&s, names, sizeof(names)) == 0 && !names[0]);
        CHECK(parse(&s, "{\"a\":[\"FILL-IN\"]}", err) < 0);   /* an array element must be a number */

        /* pairs */
        CHECK(parse(&s, "{\"p\":[\"0x10\",32,\"0x20\",64],\"q\":[1,2,3],\"r\":[],\"t\":\"x\",\"u\":[1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16]}", err) == 0);
        n = fwp_pairs(fwp_find(&s, "p"), pr, 4);
        CHECK(n == 2 && pr[0][0] == 16 && pr[0][1] == 32 && pr[1][0] == 32 && pr[1][1] == 64);
        CHECK(fwp_pairs(fwp_find(&s, "p"), pr, 1) == -2);                        /* more pairs than the caller has room for */
        CHECK(fwp_pairs(fwp_find(&s, "p"), pr, 2) == 2);                         /* exactly full is fine */
        CHECK(fwp_pairs(fwp_find(&s, "q"), pr, 4) == -1);                        /* odd count */
        CHECK(fwp_pairs(fwp_find(&s, "r"), pr, 4) == 0);                         /* empty */
        CHECK(fwp_pairs(fwp_find(&s, "t"), pr, 4) == 0);                         /* a string */
        CHECK(fwp_pairs(fwp_find(&s, "nope"), pr, 4) == 0);                      /* absent */
        CHECK(fwp_pairs(fwp_find(&s, "u"), pr, 4) == -2);
        {
            uint64_t big[8][2];

            CHECK(fwp_pairs(fwp_find(&s, "u"), big, 8) == 8 && big[7][0] == 15 && big[7][1] == 16);
        }
        CHECK(fwp_pairs(fwp_find(&s, "b-single"), pr, 4) == 0);
        CHECK(parse(&s, "{\"v\":5}", err) == 0 && fwp_pairs(fwp_find(&s, "v"), pr, 4) == -1);   /* one integer is not a pair */
    }
    {   /* single values and lists: an array where a scalar is expected, a list longer than asked for */
        uint64_t v[4] = {0}, one = 0;

        CHECK(parse(&s, "{\"a\":7,\"b\":[1,2,3],\"c\":[9],\"d\":\"x\",\"e\":[]}", err) == 0);
        CHECK(fwp_u64(fwp_find(&s, "a"), &one) == 1 && one == 7);
        CHECK(fwp_u64(fwp_find(&s, "c"), &one) == 1 && one == 9);                /* one element is a single value */
        CHECK(fwp_u64(fwp_find(&s, "b"), &one) == -1);                           /* an array where a scalar is expected */
        CHECK(fwp_u64(fwp_find(&s, "d"), &one) == 0);                            /* a string */
        CHECK(fwp_u64(fwp_find(&s, "e"), &one) == 0);                            /* empty */
        CHECK(fwp_u64(fwp_find(&s, "nope"), &one) == 0);                         /* absent */
        CHECK(fwp_list(fwp_find(&s, "b"), v, 3) == 3 && v[2] == 3);
        CHECK(fwp_list(fwp_find(&s, "b"), v, 4) == 3);
        CHECK(fwp_list(fwp_find(&s, "b"), v, 2) == -1);                          /* longer than asked for */
        CHECK(fwp_list(fwp_find(&s, "a"), v, 1) == 1 && v[0] == 7);
        CHECK(fwp_list(fwp_find(&s, "d"), v, 4) == 0 && fwp_list(fwp_find(&s, "e"), v, 4) == 0 && fwp_list(fwp_find(&s, "nope"), v, 4) == 0);
    }
    printf("fwprofile parser: %d failed\n", fails);
    return fails != 0;
}
