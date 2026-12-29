#include "aes.h"

#include <stdint.h>

/* Fast status reads of the AES engine's first page for the TLB-miss slow path (hv_mem_fast_device,
   core/mmu.c): compiled -mgeneral-regs-only (make's rule for this file) and making no calls, so it
   is safe with the guest's SIMD registers live. Only the plain status registers are answered here:
   the FIFO and every write have side effects (commands, crypto, the interrupt line) and stay with
   the ordinary MMIO callback, which runs in the helper with the guest's SIMD state saved.
   The offsets are devices/aes.c's REG_STATUS, REG_IRQ_STATUS, REG_IRQ_ENABLE, REG_WATERMARK,
   REG_Q_STATUS and REG_FLAG_INFO. The fields are read atomically: another CPU's store into the
   FIFO may update them at the same time, and a status word torn between two CPU threads would be
   worse than a value one command old. */
int hv_aes_fast_read(void *opaque, uint64_t off, unsigned size, uint64_t *out) {
    HvAes *a = opaque;
    if (!a || !out || size != 4) return 0;
    uint32_t v;
    switch (off) {
    case 0x0c: v = __atomic_load_n(&a->status, __ATOMIC_RELAXED); break;
    case 0x18: v = __atomic_load_n(&a->irq_status, __ATOMIC_RELAXED); break;
    case 0x1c: v = __atomic_load_n(&a->irq_enable, __ATOMIC_RELAXED); break;
    case 0x20: v = __atomic_load_n(&a->watermark, __ATOMIC_RELAXED); break;
    case 0x24: v = __atomic_load_n(&a->q_status, __ATOMIC_RELAXED); break;
    case 0x30: v = __atomic_load_n(&a->flag_info, __ATOMIC_RELAXED); break;
    default: return 0;
    }
    *out = v;
    return 1;
}
