#include "config.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ffs.h"
#include "../ffs_internal.h"
#ifndef _WIN32
#include <pthread.h>
#endif

/*
 * Checks how decoding uses the context's temporary buffer:
 *  - repeated FFSdecode() reuses it instead of growing it,
 *  - FFSdecode_to_buffer() and FFSdecode_in_place() never touch it, even when
 *    the conversion cannot be done in place,
 *  - FFSdecode_to_buffer() on one context from several threads gives correct
 *    results (run under TSan to check for races).
 */

#define ARR_LEN 100

typedef struct {
    int i;
    char *s;
    int n;
    double *arr;
} wrec;

/* same fields in a different order, so the conversion is not in place */
typedef struct {
    double *arr;
    int n;
    char *s;
    int i;
} rrec;

static FMField wfields[] = {{"i", "integer", sizeof(int), FMOffset(wrec *, i)},
                            {"s", "string", sizeof(char *), FMOffset(wrec *, s)},
                            {"n", "integer", sizeof(int), FMOffset(wrec *, n)},
                            {"arr", "double[n]", sizeof(double), FMOffset(wrec *, arr)},
                            {NULL, NULL, 0, 0}};
static FMStructDescRec wlist[] = {{"rec", wfields, sizeof(wrec), NULL}, {NULL, NULL, 0, NULL}};

static FMField rfields[] = {{"arr", "double[n]", sizeof(double), FMOffset(rrec *, arr)},
                            {"n", "integer", sizeof(int), FMOffset(rrec *, n)},
                            {"s", "string", sizeof(char *), FMOffset(rrec *, s)},
                            {"i", "integer", sizeof(int), FMOffset(rrec *, i)},
                            {NULL, NULL, 0, 0}};
static FMStructDescRec rlist[] = {{"rec", rfields, sizeof(rrec), NULL}, {NULL, NULL, 0, NULL}};

static char *encoded;
static size_t encoded_len;

static int
check_w(wrec *r)
{
    if ((r->i != 42) || (r->n != ARR_LEN) || strcmp(r->s, "hello, world")) return 0;
    for (int k = 0; k < ARR_LEN; k++)
        if (r->arr[k] != k) return 0;
    return 1;
}

static int
check_r(rrec *r)
{
    if ((r->i != 42) || (r->n != ARR_LEN) || strcmp(r->s, "hello, world")) return 0;
    for (int k = 0; k < ARR_LEN; k++)
        if (r->arr[k] != k) return 0;
    return 1;
}

static FFSContext
make_context(FMContext fmc, FMStructDescList target, FFSTypeHandle *handle)
{
    FFSContext c = create_FFSContext_FM(fmc);
    FFSTypeHandle h = FFSTypeHandle_from_encode(c, encoded);
    establish_conversion(c, h, target);
    if (handle) *handle = h;
    return c;
}

#ifndef _WIN32
#define THREADS 8
#define THREAD_ITERS 1000
static FFSContext shared_c;
static size_t shared_len;

static void *
decode_thread(void *arg)
{
    char *dest = malloc(shared_len);
    long ok = 1;
    (void)arg;
    for (int iter = 0; iter < THREAD_ITERS; iter++) {
        if (!FFSdecode_to_buffer(shared_c, encoded, dest) || !check_r((rrec *)dest)) {
            ok = 0;
            break;
        }
    }
    free(dest);
    return (void *)ok;
}
#endif

int
main()
{
    int fail = 0;
    double data[ARR_LEN];
    for (int k = 0; k < ARR_LEN; k++) data[k] = k;
    wrec w = {42, "hello, world", ARR_LEN, data};

    FMContext fmc = create_FMcontext();
    FFSBuffer b = create_FFSBuffer();
    FMFormat f = register_data_format(fmc, wlist);
    encoded = FFSencode(b, f, &w, &encoded_len);

    /* FFSdecode with a native-layout target must reuse the context buffer */
    {
        FFSContext c = make_context(fmc, wlist, NULL);
        size_t len = FFS_est_decode_length(c, encoded, encoded_len);
        char *dest = malloc(len);
        ssize_t first_size = 0;
        for (int iter = 0; iter < 1000; iter++) {
            if (!FFSdecode(c, encoded, dest) || !check_w((wrec *)dest)) {
                printf("FFSdecode gave a bad result\n");
                fail++;
                break;
            }
            if (iter == 0) first_size = c->tmp.tmp_buffer_size;
        }
        if (c->tmp.tmp_buffer_size != first_size) {
            printf("FFSdecode grew the context buffer from %zd to %zd bytes\n", (ssize_t)first_size,
                   (ssize_t)c->tmp.tmp_buffer_size);
            fail++;
        }
        free(dest);
        free_FFSContext(c);
    }

    /* caller-buffer decodes with a conversion that is not in place */
    {
        FFSTypeHandle h;
        FFSContext c = make_context(fmc, rlist, &h);
        size_t len = FFS_est_decode_length(c, encoded, encoded_len);
        char *dest = malloc(len);
        char *copy = malloc(encoded_len);
        void *in_place;
        if (FFSdecode_in_place_possible(h)) {
            printf("expected a conversion that is not in place\n");
            fail++;
        }
        if (!FFSdecode_to_buffer(c, encoded, dest) || !check_r((rrec *)dest)) {
            printf("FFSdecode_to_buffer gave a bad result\n");
            fail++;
        }
        memcpy(copy, encoded, encoded_len);
        if (!FFSdecode_in_place(c, copy, &in_place) || !check_r((rrec *)in_place)) {
            printf("FFSdecode_in_place gave a bad result\n");
            fail++;
        }
        if (c->tmp.tmp_buffer != NULL) {
            printf("caller-buffer decode used the context buffer\n");
            fail++;
        }
        free(copy);
        free(dest);
        free_FFSContext(c);
    }

#ifndef _WIN32
    /* concurrent caller-buffer decodes on one context */
    {
        pthread_t threads[THREADS];
        shared_c = make_context(fmc, rlist, NULL);
        shared_len = FFS_est_decode_length(shared_c, encoded, encoded_len);
        for (int t = 0; t < THREADS; t++) pthread_create(&threads[t], NULL, decode_thread, NULL);
        for (int t = 0; t < THREADS; t++) {
            void *ok;
            pthread_join(threads[t], &ok);
            if (!ok) {
                printf("threaded FFSdecode_to_buffer gave a bad result\n");
                fail++;
            }
        }
        free_FFSContext(shared_c);
    }
#endif

    free_FFSBuffer(b);
    free_FMcontext(fmc);
    if (fail) printf("decode_tmp_test: %d failure(s)\n", fail);
    return fail != 0;
}
