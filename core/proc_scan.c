#include "proc_scan.h"

#include <string.h>

/* XNU's struct proc starts with p_list (a LIST_ENTRY): le_next at +0 and le_prev at +8.
   allproc is a LIST_HEAD; new processes are inserted at its head, so for every element
   its le_prev points at the previous element's le_next field (that element's own address,
   since p_list is first in struct proc) or, for the first element, at allproc's head
   pointer. The command_t and proc_name_t fields sit 17 bytes apart and hold the same name. */
#define PROC_LINK_PREV 8u
#define PROC_WINDOW 0x1000u /* how much of a proc_t is read to find its name fields */
#define PROC_MAX_HOPS 8192u

static int name_char(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
           c == ' ' || c == '.' || c == '-' || c == '_';
}

int hv_proc_name_at(const uint8_t *proc, size_t size, uint32_t comm_off, char name[33]) {
    size_t off = comm_off;
    if (!proc || off > size || size - off < 17u + 33u) return 0;
    const uint8_t *full = proc + off + 17, *end = memchr(full, 0, 33);
    if (!end || end == full) return 0;
    size_t n = (size_t)(end - full), short_n = n < 16 ? n : 16;
    if (memcmp(proc + off, full, short_n) || proc[off + short_n]) return 0;
    for (size_t i = 0; i < n; i++)
        if (!name_char(full[i])) return 0;
    if (name) {
        memcpy(name, full, n);
        name[n] = 0;
    }
    return 1;
}

uint32_t hv_proc_name_offset(const uint8_t *proc, size_t size) {
    if (!proc || size < 1u + 17u + 33u) return 0;
    for (size_t off = 1; off <= size - (17u + 33u); off++) {
        if (!name_char(proc[off + 17])) continue;
        if (hv_proc_name_at(proc, size, (uint32_t)off, NULL)) return (uint32_t)off;
    }
    return 0;
}

int hv_proc_list_has(const char *name, uint64_t any_proc, HvProcRead read, void *ctx) {
    if (!name || !read || !any_proc) return 0;
    if ((any_proc >> 40) != 0xfffffe || (any_proc & 7)) return 0;
    uint8_t window[PROC_WINDOW];
    size_t got = read(ctx, any_proc, window, sizeof window);
    uint32_t off = hv_proc_name_offset(window, got);
    if (!off) return 0;
    /* Towards the head through le_prev (newer processes), then towards the tail
       through le_next (older ones): from the one starting proc that reaches the whole
       list, whatever its place on it. */
    uint64_t at = any_proc;
    for (unsigned hop = 0; hop < PROC_MAX_HOPS; hop++) {
        uint8_t fields[17u + 33u];
        char proc_name[33];
        got = read(ctx, at + off, fields, sizeof fields);
        if (got < sizeof fields || !hv_proc_name_at(fields, got, 0, proc_name)) break;
        if (strcmp(proc_name, name) == 0) return 1;
        uint64_t prev = 0;
        if (read(ctx, at + PROC_LINK_PREV, &prev, sizeof prev) != sizeof prev) break;
        if ((prev >> 40) != 0xfffffe || (prev & 7)) break; /* the list head: no previous element */
        uint64_t back = 0;
        if (read(ctx, prev, &back, sizeof back) != sizeof back || back != at) break;
        /* prev is the previous element's own address when it is a proc_t, and allproc's
           head address for the first element; a proc_t has the name pair there, a list
           head does not. */
        uint8_t prev_fields[17u + 33u];
        got = read(ctx, prev + off, prev_fields, sizeof prev_fields);
        if (got < sizeof prev_fields || !hv_proc_name_at(prev_fields, got, 0, NULL)) break;
        at = prev;
    }
    at = any_proc;
    for (unsigned hop = 0; hop < PROC_MAX_HOPS; hop++) {
        uint64_t next = 0;
        if (read(ctx, at, &next, sizeof next) != sizeof next || !next) break;
        if ((next >> 40) != 0xfffffe || (next & 7)) break;
        uint8_t fields[17u + 33u];
        char proc_name[33];
        got = read(ctx, next + off, fields, sizeof fields);
        if (got < sizeof fields || !hv_proc_name_at(fields, got, 0, proc_name)) break;
        if (strcmp(proc_name, name) == 0) return 1;
        at = next;
    }
    return 0;
}
