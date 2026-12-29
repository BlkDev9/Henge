#include "harness.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The code-check hash (HV_CODE_CHECK): hv_code_hash_page notes a page when it first becomes code
   and hv_code_check_all re-hashes it to find pages whose bytes moved without their translations
   being dropped. The value is runtime-only -- the code_hash array never reaches a file -- so the
   change from the serial multiply chain to the CRC32 unit's four chains is safe; what the tests
   hold is the property the detector needs: the same bytes hash the same, a word's change moves the
   hash, and the note/check pair answers it. */

static int test_hash_shape(void) {
    static uint8_t page[1u << HV_TLB_PAGE_BITS];
    for (size_t i = 0; i < sizeof page; i++) page[i] = (uint8_t)(i * 0x9e + (i >> 5));
    int bad = 0;
    uint64_t h = hv_code_hash_page(page);
    bad |= hv_code_hash_page(page) != h;         /* the same bytes, the same value */
    bad |= !(h & 1);                             /* never 0: that is "not noted" */
    for (int k = 0; k < 16; k++) {               /* one word's change moves it, wherever it sits */
        size_t at = (size_t)k * 1024;
        uint64_t save;
        memcpy(&save, page + at, 8);
        uint64_t n = save ^ 0x87654321000000ull;
        memcpy(page + at, &n, 8);
        bad |= hv_code_hash_page(page) == h;
        memcpy(page + at, &save, 8);
        bad |= hv_code_hash_page(page) != h;
    }
    printf("code hash: %s\n", bad ? "FAIL" : "ok");
    return bad;
}

/* The note/check pair: a noted page answers until its bytes change, then exactly once. */
static int test_check_walk(void) {
    setenv("HV_CODE_CHECK", "1", 1);
    static HvMachine m;
    if (hv_machine_init(&m, 1u << 20)) return 1;
    uint8_t *ram = aligned_alloc(16384, 4 * (1u << HV_TLB_PAGE_BITS));
    if (!ram) return 1;
    if (hv_machine_add_ram(&m, 0x1000000ull, 4 * (1u << HV_TLB_PAGE_BITS), ram, 0) != 0) return 1;
    HvRam *r = hv_ram_lookup(&m, 0x1000000ull);
    int bad = !r || !r->code_hash;
    /* A page becomes code: the note stores what it holds (lookup sets the page's code mark too). */
    for (size_t i = 0; i < (size_t)1 << HV_TLB_PAGE_BITS; i += 4096) ram[i] = 0x14;
    if (!bad) hv_code_check_note(r, 0);
    if (!bad) r->code_pages[0] = 1;
    if (!bad) bad = hv_code_check_all(&m) != 0;    /* unchanged: nothing to say */
    /* The bytes move under the kept translations: one check says so, and only one. */
    ram[8] = 0xd5;
    if (!bad) bad = hv_code_check_all(&m) != 1;
    if (!bad) bad = hv_code_check_all(&m) != 0;    /* re-noted by the same call */
    ram[8] = 0x14;
    if (!bad) bad = hv_code_check_all(&m) != 1;    /* back is still a change */
    /* A page marked as code but never noted answers nothing, and so does one not marked. */
    ram[(size_t)1 << HV_TLB_PAGE_BITS] = 0x14;
    r->code_pages[1] = 1;
    if (!bad) bad = hv_code_check_all(&m) != 0;
    if (bad) printf("  code check walk failed\n");
    hv_machine_free(&m);
    free(ram);
    unsetenv("HV_CODE_CHECK");
    printf("code check walk: %s\n", bad ? "FAIL" : "ok");
    return bad;
}

int main(void) {
    int bad = 0;
    bad |= test_hash_shape();
    bad |= test_check_walk();
    printf("%s\n", bad ? "FAIL" : "ok");
    return bad;
}
