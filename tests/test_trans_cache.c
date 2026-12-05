/* core/trans_cache.c: metadata-only translation cache dump/replay. */
#define _GNU_SOURCE
#include "trans_cache.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static const char *tmp_path(void) { return "/tmp/henge-trans-cache-test.bin"; }

int main(void) {
    /* init/free */
    HvTransCache c;
    CHECK(hv_trans_cache_init(&c, 4) == 0);
    CHECK(c.capacity == 4 && c.count == 0 && c.entries != NULL);
    hv_trans_cache_free(&c);
    CHECK(c.entries == NULL && c.capacity == 0);

    /* zero capacity is legal (holds nothing) */
    CHECK(hv_trans_cache_init(&c, 0) == 0);
    HvTransCacheEntry e = { .va = 0x1000, .pa = 0x2000, .flags = 3, .ninsns = 7, .gen = 9, .jit_gen = 2 };
    CHECK(hv_trans_cache_add(&c, &e) == -1); /* full */
    hv_trans_cache_free(&c);

    /* round trip */
    CHECK(hv_trans_cache_init(&c, 8) == 0);
    for (uint64_t i = 0; i < 3; i++) {
        HvTransCacheEntry x = { .va = 0x4000 + i * 0x100, .pa = 0x8000 + i * 0x100,
                                .flags = (uint32_t)(i + 1), .ninsns = (uint8_t)(i + 2),
                                .gen = (uint32_t)(10 + i), .jit_gen = (uint32_t)(20 + i) };
        CHECK(hv_trans_cache_add(&c, &x) == 0);
    }
    CHECK(c.count == 3);
    CHECK(hv_trans_cache_dump(&c, tmp_path()) == 0);

    HvTransCache c2;
    memset(&c2, 0, sizeof c2);
    CHECK(hv_trans_cache_load(&c2, tmp_path()) == 0);
    CHECK(c2.count == 3 && c2.capacity == 3);
    for (size_t i = 0; i < 3; i++) {
        CHECK(c2.entries[i].va == c.entries[i].va);
        CHECK(c2.entries[i].pa == c.entries[i].pa);
        CHECK(c2.entries[i].flags == c.entries[i].flags);
        CHECK(c2.entries[i].ninsns == c.entries[i].ninsns);
        CHECK(c2.entries[i].gen == c.entries[i].gen);
        CHECK(c2.entries[i].jit_gen == c.entries[i].jit_gen);
    }
    hv_trans_cache_free(&c);
    hv_trans_cache_free(&c2);

    /* corrupt: bad magic */
    FILE *f = fopen(tmp_path(), "rb+");
    CHECK(f != NULL);
    if (f) { fputc(0, f); fclose(f); }
    HvTransCache c3;
    memset(&c3, 0, sizeof c3);
    CHECK(hv_trans_cache_init(&c3, 4) == 0);
    CHECK(hv_trans_cache_load(&c3, tmp_path()) == -1);
    CHECK(c3.count == 0);
    hv_trans_cache_free(&c3);

    /* corrupt: trailing byte */
    CHECK(hv_trans_cache_init(&c, 2) == 0);
    HvTransCacheEntry y = { .va = 1, .pa = 2, .flags = 0, .ninsns = 1, .gen = 0, .jit_gen = 0 };
    CHECK(hv_trans_cache_add(&c, &y) == 0);
    CHECK(hv_trans_cache_dump(&c, tmp_path()) == 0);
    hv_trans_cache_free(&c);
    /* append a trailing byte */
    f = fopen(tmp_path(), "ab");
    CHECK(f != NULL);
    if (f) { fputc(0, f); fclose(f); }
    CHECK(hv_trans_cache_init(&c3, 2) == 0);
    CHECK(hv_trans_cache_load(&c3, tmp_path()) == -1);
    hv_trans_cache_free(&c3);

    /* find */
    CHECK(hv_trans_cache_init(&c, 4) == 0);
    HvTransCacheEntry fa = { .va = 5, .pa = 6, .flags = 7, .ninsns = 8, .gen = 9, .jit_gen = 10 };
    CHECK(hv_trans_cache_add(&c, &fa) == 0);
    CHECK(hv_trans_cache_find(&c, 5, 6, 7, 9, 10) == 0);
    CHECK(hv_trans_cache_find(&c, 5, 6, 7, 9, 11) == -1);
    CHECK(hv_trans_cache_find(&c, 1, 2, 3, 4, 5) == -1);
    hv_trans_cache_free(&c);

    /* reset keeps allocation */
    CHECK(hv_trans_cache_init(&c, 4) == 0);
    CHECK(hv_trans_cache_add(&c, &y) == 0);
    CHECK(c.count == 1);
    hv_trans_cache_reset(&c);
    CHECK(c.count == 0 && c.capacity == 4 && c.entries != NULL);
    hv_trans_cache_free(&c);

    /* env hook */
    /* ensure unset -> NULL (best effort; may be set in environment) */
    /* set and read */
    setenv("HV_TRANS_CACHE", "/tmp/henge-cache.bin", 1);
    CHECK(hv_trans_cache_env_path() != NULL);
    CHECK(strcmp(hv_trans_cache_env_path(), "/tmp/henge-cache.bin") == 0);
    CHECK(hv_trans_cache_dump_env() != NULL);
    CHECK(hv_trans_cache_load_env() != NULL);
    unsetenv("HV_TRANS_CACHE");
    unsetenv("HV_TRANS_CACHE_PATH");
    unsetenv("HV_CACHE_FILE");

    remove(tmp_path());
    printf("trans_cache: %d failures\n", failures);
    return failures != 0;
}