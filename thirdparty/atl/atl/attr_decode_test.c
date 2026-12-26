/*
 * Decoding of encoded attribute lists must never read outside the buffer it
 * is given: every truncation either decodes to the original list or returns
 * NULL, and malformed headers and types return NULL.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "atl.h"
#ifdef _MSC_VER
#define strdup _strdup
#pragma warning(disable: 4996)
#endif

static int failures = 0;

#define CHECK(cond, ...)                                                        \
    do {                                                                       \
        if (!(cond)) {                                                         \
            printf("FAIL line %d: ", __LINE__);                                \
            printf(__VA_ARGS__);                                               \
            printf("\n");                                                      \
            failures++;                                                        \
        }                                                                      \
    } while (0)

static int
same_list(attr_list a, attr_list b)
{
    return attr_list_subset(a, b) && attr_list_subset(b, a);
}

/* decode len bytes from an exactly-sized copy, so overreads are detectable */
static attr_list
decode_copy(const void *encoded, size_t len)
{
    char *copy = malloc(len ? len : 1);
    attr_list l;
    memcpy(copy, encoded, len);
    l = decode_attr_from_xmit_len(copy, len);
    free(copy);
    return l;
}

int
main()
{
    attr_list list = create_attr_list();
    AttrBuffer b = create_AttrBuffer();
    char opaque[7] = {1, 2, 3, 4, 5, 6, 7};
    attr_value atom_val;
    unsigned char *encoded;
    int len;
    size_t n;
    attr_list l;

    add_int_attr(list, 1001, 42);
    add_long_attr(list, 1002, 1234567890L);
    add_double_attr(list, 1003, 2.5);
    atom_val = (attr_value)(long)77;
    add_attr(list, 1004, Attr_Atom, atom_val);
    add_string_attr(list, 1005, strdup("a string value"));
    {
        char *op = malloc(sizeof(opaque)); /* the list takes ownership */
        memcpy(op, opaque, sizeof(opaque));
        add_opaque_attr(list, 1006, sizeof(opaque), op);
    }
    add_string_attr(list, 1007, strdup("x"));

    encoded = encode_attr_for_xmit(list, b, &len);

    l = decode_copy(encoded, len);
    CHECK(l != NULL, "full-length decode failed");
    if (l) {
        CHECK(same_list(list, l), "full-length decode differs");
        free_attr_list(l);
    }

    for (n = 0; n < (size_t)len; n++) {
        l = decode_copy(encoded, n);
        if (l) {
            CHECK(same_list(list, l), "truncation to %zu decoded a different list", n);
            free_attr_list(l);
        }
    }

    {
        /* type field of the first non-integer attribute, past the int attrs */
        unsigned char *bad = malloc(len);
        size_t type_off = 4 + (size_t)encoded[1] * 8 + 4;
        int bogus = 99;
        memcpy(bad, encoded, len);
        memcpy(bad + type_off, &bogus, 4);
        CHECK(decode_attr_from_xmit_len(bad, len) == NULL, "unknown type accepted");

        /* other_attr_count larger than the data present */
        memcpy(bad, encoded, len);
        bad[2] = 200;
        CHECK(decode_attr_from_xmit_len(bad, len) == NULL, "inflated count accepted");

        /* int_attr_count larger than the data present */
        memcpy(bad, encoded, len);
        bad[1] = 200;
        CHECK(decode_attr_from_xmit_len(bad, len) == NULL, "inflated int count accepted");
        free(bad);
    }

    {
        /* a string attribute with a negative length */
        attr_list s = create_attr_list();
        AttrBuffer sb = create_AttrBuffer();
        int slen;
        unsigned char *enc, *bad;
        short neg = -2;
        add_string_attr(s, 2001, strdup("abc"));
        enc = encode_attr_for_xmit(s, sb, &slen);
        bad = malloc(slen);
        memcpy(bad, enc, slen);
        memcpy(bad + 4 + 8, &neg, 2);
        CHECK(decode_attr_from_xmit_len(bad, slen) == NULL, "negative length accepted");

        /* a string attribute that is not NUL-terminated */
        memcpy(bad, enc, slen);
        bad[4 + 8 + 2 + 3] = 'd';
        CHECK(decode_attr_from_xmit_len(bad, slen) == NULL, "unterminated string accepted");
        free(bad);
        free_AttrBuffer(sb);
        free_attr_list(s);
    }

    {
        /* every truncation of the base64 form decodes or fails cleanly */
        char *str, *prefix;
        size_t slen;
        putenv("ATL_BASE64_STRINGS=1");
        str = attr_list_to_string(list);
        slen = strlen(str);
        prefix = malloc(slen + 1);
        for (n = 0; n < slen; n++) {
            memcpy(prefix, str, n);
            prefix[n] = 0;
            l = attr_list_from_string(prefix);
            if (l) {
                CHECK(same_list(list, l), "string prefix %zu decoded a different list", n);
                free_attr_list(l);
            }
        }
        l = attr_list_from_string(str);
        CHECK(l && same_list(list, l), "full string decode failed");
        free_attr_list(l);
        free(prefix);
        free(str);
    }

    free_AttrBuffer(b);
    free_attr_list(list);
    if (failures == 0) printf("attr_decode_test passed\n");
    return failures != 0;
}
