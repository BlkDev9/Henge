#ifndef HENGEVM_LEGACY_VMM_H
#define HENGEVM_LEGACY_VMM_H

#include <stddef.h>
#include <stdint.h>

#include "cpu.h"

struct HvMachine;

/* Account compatibility (opt-in in liukaixiang817/Henge's codex/icloud-macos15-26-27, on here): the
   guest's own answer to XNU's `vmm-present` sysctl is changed for the processes that talk to Apple's
   account, activation and cloud services, and left alone for everything else. The handler is found by
   its complete instruction shape and the "vmm-present" key string that shape resolves to, and the
   caller by its process name, so one build answers for every macOS version Henge runs: an update
   keeps the hook, and a kernel whose handler does not match keeps the truthful answer. Nothing on
   disk, in the kernel's files, in SIP, in the boot policy or in any Apple private flag changes. */

/* The proc command_t offset measured on the kernels in the field (0x5cc on macOS 15 and 26, 0x5bc on
   27.2, 0x5ab on 27.3). Only a starting value for callers that do not find their own, such as the
   tests: a live machine discovers the offset from the process it is looking at. */
#define HV_LEGACY_PROC_COMM 0x5ccu
/* How much of the process the live hook reads: one proc_t's name fields, command_t then proc_name_t,
   at 0x5cc and below (the highest layout measured). It stops short of the next allocation in the
   proc zone: a 4 KB read reaches the next process's fields, and the hook took that process's name
   for the caller's, so a caller the policy does not route read VMM=0 as well. */
#define HV_LEGACY_PROC_SCAN 0x600u

/* 1 if the 26 instructions at code are the verified vmm-present sysctl handler (legacy_vmm_policy.c). */
int hv_legacy_vmm_match(const uint8_t *code, size_t size);
/* The process name at off, "command" and full name agreeing. Any offset that fits is accepted. */
int hv_legacy_vmm_process_name_at(const uint8_t *proc, size_t size, size_t off, char name[33]);
/* The name if that process is one the policy routes, and the list's own spelling of it. */
int hv_legacy_vmm_process_at(const uint8_t *proc, size_t size, size_t comm, const char **name);
int hv_legacy_vmm_process(const uint8_t *proc, size_t size, const char **name);
/* The command_t offset in this process, found from its own name fields, or 0 if no name the policy
   routes is in it. The offset is a property of the kernel, so a machine keeps the first one found. */
size_t hv_legacy_vmm_find_offset(const uint8_t *proc, size_t size);

/* The translator calls this at the one instruction the handler's guarded sysctl takes answers from.
   Returns 1 (and publishes the site) only for the verified handler: its exact instruction shape, or
   for a reshaped later kernel the answer instruction plus the vmm-present key string. 0 leaves the
   instruction alone. No kernel version is required. */
int hv_legacy_vmm_handle(HvCpu *cpu, uint64_t pc);
/* Installs the hook on a machine, before its CPUs start. */
void hv_legacy_vmm_configure(struct HvMachine *machine);

#endif
