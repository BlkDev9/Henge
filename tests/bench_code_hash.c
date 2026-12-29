/* A one-off bench for the code-check page hash (core/machine.c, hv_code_hash_page): the serial
   FNV chain it was, the same shape with four independent accumulators, and the host's crc32cx
   one and four chains a time. The engine now uses the crc32cx four-chain form (the CHANGELOG's
   entry has the measured numbers); this stays to re-measure the candidates on another host.
   Same flags the engine's per-file rules use; nothing is asserted. */
#include <arm_acle.h>
#include <mach/mach_time.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define PAGE (1u << 14)

__attribute__((noinline)) static uint64_t hash_serial(const uint8_t *page) {
    const uint64_t *w = (const uint64_t *)page;
    uint64_t h = 0x9e3779b97f4a7c15ull;
    for (size_t i = 0; i < PAGE / 8; i++) h = (h ^ w[i]) * 0x100000001b3ull + (h >> 29);
    return h | 1;
}

__attribute__((noinline)) static uint64_t hash_ilp4(const uint8_t *page) {
    const uint64_t *w = (const uint64_t *)page;
    uint64_t a = 0x9e3779b97f4a7c15ull, b = 0xc2b2ae3d27d4eb4full,
             c = 0x165667b19e3779f9ull, d = 0x27d4eb2f165667c5ull;
    size_t n = PAGE / 8;
    size_t i = 0;
    for (; i + 4 <= n; i += 4) {
        a = (a ^ w[i + 0]) * 0x100000001b3ull + (a >> 29);
        b = (b ^ w[i + 1]) * 0x100000001b3ull + (b >> 29);
        c = (c ^ w[i + 2]) * 0x100000001b3ull + (c >> 29);
        d = (d ^ w[i + 3]) * 0x100000001b3ull + (d >> 29);
    }
    for (; i < n; i++) a = (a ^ w[i]) * 0x100000001b3ull + (a >> 29);
    uint64_t h = (a * 0x100000001b3ull) ^ (b * 0xc2b2ae3d27d4eb4full) ^
                 (c * 0x165667b19e3779f9ull) ^ (d * 0x27d4eb2f165667c5ull);
    h ^= h >> 29;
    return h | 1;
}

__attribute__((noinline)) static uint64_t hash_crc1(const uint8_t *page) {
    const uint64_t *w = (const uint64_t *)page;
    uint64_t h = 0;
    for (size_t i = 0; i < PAGE / 8; i++) h = __crc32cd((uint32_t)h, w[i]);
    return ((uint64_t)h << 32) | h | 1;
}

__attribute__((noinline)) static uint64_t hash_crc4(const uint8_t *page) {
    const uint64_t *w = (const uint64_t *)page;
    uint32_t a = 0, b = 0, c = 0, d = 0;
    size_t n = PAGE / 8;
    size_t i = 0;
    for (; i + 4 <= n; i += 4) {
        a = __crc32cd(a, w[i + 0]);
        b = __crc32cd(b, w[i + 1]);
        c = __crc32cd(c, w[i + 2]);
        d = __crc32cd(d, w[i + 3]);
    }
    for (; i < n; i++) a = __crc32cd(a, w[i]);
    uint64_t h = ((uint64_t)a << 32) ^ b ^ ((uint64_t)c << 16) ^ ((uint64_t)d << 48);
    return h | 1;
}

static volatile uint64_t sink;

int main(void) {
    static uint8_t page[PAGE];
    for (size_t i = 0; i < PAGE; i++) page[i] = (uint8_t)(i * 0x9e + (i >> 5));
    printf("serial %016llx ilp4 %016llx crc1 %016llx crc4 %016llx (differ by design)\n",
           (unsigned long long)hash_serial(page), (unsigned long long)hash_ilp4(page),
           (unsigned long long)hash_crc1(page), (unsigned long long)hash_crc4(page));
    const uint64_t iters = 20000;
    struct { const char *name; uint64_t (*fn)(const uint8_t *); } cases[] = {
        {"serial", hash_serial}, {"ilp4", hash_ilp4}, {"crc1", hash_crc1}, {"crc4", hash_crc4},
    };
    for (int round = 0; round < 3; round++) {
        for (unsigned k = 0; k < sizeof cases / sizeof *cases; k++) {
            uint64_t t0 = mach_absolute_time();
            for (uint64_t j = 0; j < iters; j++) {
                *(uint64_t *)(page + (size_t)(j & 0x3ff8)) = j; /* the page changes: no hoisting */
                sink += cases[k].fn(page);
            }
            uint64_t dt = mach_absolute_time() - t0;
            double ns = (double)dt / 24.0 / (double)iters;
            printf("round %d: %-7s dt %llu ticks, %.0f ns/page (%.2f GB/s, sink %llx)\n", round, cases[k].name,
                   (unsigned long long)dt, ns, (double)PAGE / ns / 1024.0 / 1024.0 / 1024.0 * 1e9,
                   (unsigned long long)sink);
        }
    }
    return 0;
}
