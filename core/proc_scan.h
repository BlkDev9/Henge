/* The guest's process list (XNU's allproc), read through the guest's kernel page tables. */
#ifndef HENGEVM_PROC_SCAN_H
#define HENGEVM_PROC_SCAN_H

#include <stddef.h>
#include <stdint.h>

/* Reads guest kernel memory at va into out. Returns how many bytes were read, stopping at
   the first page that is not mapped (partial reads are fine). */
typedef size_t (*HvProcRead)(void *ctx, uint64_t va, void *out, size_t n);

/* 1 if a process named name is on the guest's process list with any_proc (any proc_t
   address on allproc) as the starting point. The walk goes both ways through p_list
   (le_prev towards the head, le_next towards the tail), so it covers the list whatever
   the starting process's place on it, asleep or not, and stops at the ends or after a
   bounded number of hops. */
int hv_proc_list_has(const char *name, uint64_t any_proc, HvProcRead read, void *ctx);

/* The command_t offset in a proc_t buffer where the adjacent command_t and proc_name_t
   fields (17 bytes apart) hold the same name, or 0 if the buffer has no such pair. The
   offset differs between kernels, so it is found from the buffer itself. */
uint32_t hv_proc_name_offset(const uint8_t *proc, size_t size);

/* The name from the command_t/proc_name_t pair at comm_off in a proc_t buffer, or 0. */
int hv_proc_name_at(const uint8_t *proc, size_t size, uint32_t comm_off, char name[33]);

#endif
