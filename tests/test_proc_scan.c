/* tests/test_proc_scan.c: the guest process-list walk (core/proc_scan.c) on a fake list. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "proc_scan.h"

#define BASE 0xfffffe0000000000ull
#define MEM_SIZE 0x20000u
#define STRIDE 0x1000u

static uint8_t mem[MEM_SIZE];
static int failures;

static void check(int ok, int line) {
    if (!ok) {
        printf("FAIL tests/test_proc_scan.c:%d\n", line);
        failures++;
    }
}

static size_t fake_read(void *ctx, uint64_t va, void *out, size_t n) {
    (void)ctx;
    if (va < BASE) return 0;
    size_t off = (size_t)(va - BASE);
    if (off >= MEM_SIZE) return 0;
    if (n > MEM_SIZE - off) n = MEM_SIZE - off;
    memcpy(out, mem + off, n);
    return n;
}

static void put64(size_t at, uint64_t v) { memcpy(mem + at, &v, 8); }

/* A proc_t at slot: p_list links and the command_t/proc_name_t pair at comm. */
static void put_proc(unsigned slot, uint64_t next, uint64_t prev, unsigned comm, const char *name) {
    size_t at = (size_t)slot * STRIDE;
    memset(mem + at, 0, STRIDE);
    put64(at, next);
    put64(at + 8, prev);
    size_t n = strlen(name);
    memcpy(mem + at + comm, name, n);
    memcpy(mem + at + comm + 17, name, n);
}

static uint64_t proc_at(unsigned slot) { return BASE + (uint64_t)slot * STRIDE; }

/* List order (head to tail): slot 4, 3, 2, 1. Returns the oldest proc (slot 1). */
static uint64_t build_list(unsigned comm, const char *n1, const char *n2, const char *n3, const char *n4) {
    memset(mem, 0, sizeof mem);
    put_proc(1, 0, proc_at(2), comm, n1);
    put_proc(2, proc_at(1), proc_at(3), comm, n2);
    put_proc(3, proc_at(2), proc_at(4), comm, n3);
    put_proc(4, proc_at(3), BASE + 0x100, comm, n4);
    put64(0x100, proc_at(4)); /* allproc's head pointer: points at the first element */
    return proc_at(1);
}

int main(void) {
    /* A sleeping SecurityAgent on the list is found from an older process. */
    uint64_t oldest = build_list(0x5cc, "launchd", "WindowServer", "SecurityAgent", "Finder");
    check(hv_proc_list_has("SecurityAgent", oldest, fake_read, NULL) == 1, __LINE__);
    check(hv_proc_list_has("SecurityAgent", proc_at(2), fake_read, NULL) == 1, __LINE__);
    check(hv_proc_list_has("Finder", oldest, fake_read, NULL) == 1, __LINE__);
    check(hv_proc_list_has("loginwindow", oldest, fake_read, NULL) == 0, __LINE__);
    check(hv_proc_list_has("Security", oldest, fake_read, NULL) == 0, __LINE__);
    check(hv_proc_list_has("SecurityAgentX", oldest, fake_read, NULL) == 0, __LINE__);

    /* Another kernel's name fields sit at another offset; the buffer says where. */
    oldest = build_list(0x3a4, "launchd", "loginwindow", "SecurityAgent", "Dock");
    check(hv_proc_list_has("SecurityAgent", oldest, fake_read, NULL) == 1, __LINE__);

    /* The walk from a newer process goes towards the tail (le_next) and finds an older one. */
    oldest = build_list(0x5cc, "SecurityAgent", "WindowServer", "Finder", "Dock");
    check(hv_proc_list_has("SecurityAgent", proc_at(4), fake_read, NULL) == 1, __LINE__);
    check(hv_proc_list_has("SecurityAgent", proc_at(2), fake_read, NULL) == 1, __LINE__);

    /* A list without the target ends at its head. */
    oldest = build_list(0x5bc, "launchd", "loginwindow", "WindowServer", "Finder");
    check(hv_proc_list_has("SecurityAgent", oldest, fake_read, NULL) == 0, __LINE__);

    /* A malformed link stops the walk instead of looping or reading wild memory. */
    build_list(0x5cc, "launchd", "WindowServer", "Finder", "Dock");
    put64(1 * STRIDE + 8, 0x1234567890ull);
    check(hv_proc_list_has("SecurityAgent", proc_at(1), fake_read, NULL) == 0, __LINE__);
    build_list(0x5cc, "launchd", "WindowServer", "Finder", "Dock");
    put64(1 * STRIDE, proc_at(1));     /* le_next and le_prev pointing at itself */
    put64(1 * STRIDE + 8, proc_at(1));
    check(hv_proc_list_has("SecurityAgent", proc_at(1), fake_read, NULL) == 0, __LINE__);

    /* The name pair needs both fields agreeing, and a name that reads as text. */
    uint8_t bad[64] = {0};
    memcpy(bad + 4, "loginwindow", 11);
    memcpy(bad + 4 + 17, "loginwindow", 11);
    check(hv_proc_name_offset(bad, sizeof bad) == 4, __LINE__);
    bad[4 + 17] = 'X'; /* the two fields no longer agree at that offset */
    check(hv_proc_name_at(bad, sizeof bad, 4, NULL) == 0, __LINE__);
    uint8_t empty[64] = {0};
    check(hv_proc_name_offset(empty, sizeof empty) == 0, __LINE__);

    if (failures) {
        printf("test_proc_scan: %d failures\n", failures);
        return 1;
    }
    printf("test_proc_scan: all pass\n");
    return 0;
}
