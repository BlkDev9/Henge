#ifndef HENGEVM_TRANS_CACHE_H
#define HENGEVM_TRANS_CACHE_H

#include <stddef.h>
#include <stdint.h>

/* A translation cache that keeps only block metadata (guest VA/PA, flags,
   instruction count, page and JIT generations). It deliberately stores no
   host code pointers or JIT bytes: those cannot survive a process restart
   without rebasing, and replaying them blindly would jump into stale memory.
   Phase 1 is scaffolding only -- it proves the dump/replay format, the
   validation and the env hook, so later phases can add real population and
   invalidation on top of it. */

#define HV_TRANS_CACHE_MAGIC   0x48565443u   /* "HVTC" */
#define HV_TRANS_CACHE_VERSION 1u

/* One translated block's metadata, as it would be keyed in the cache. */
typedef struct HvTransCacheEntry {
    uint64_t va;       /* guest virtual address of the block */
    uint64_t pa;       /* guest physical address of the block */
    uint32_t flags;    /* HV_BLOCK_* flags the translation depended on */
    uint8_t  ninsns;   /* number of guest instructions in the block */
    uint32_t gen;      /* page_gen of its RAM page when translated */
    uint32_t jit_gen;  /* full-flush count when it was made */
} HvTransCacheEntry;

typedef struct HvTransCache {
    HvTransCacheEntry *entries;
    size_t capacity;   /* allocated entries */
    size_t count;      /* entries in use */
} HvTransCache;

/* Allocate an empty cache. Returns 0 on success, -1 on allocation failure. */
int hv_trans_cache_init(HvTransCache *c, size_t capacity);

/* Release the entries. Safe on a zeroed cache. */
void hv_trans_cache_free(HvTransCache *c);

/* Drop every entry without freeing the allocation. */
void hv_trans_cache_reset(HvTransCache *c);

/* Append one entry. Returns 0 on success, -1 when full. Duplicate metadata is
   not rejected here: population policy belongs to the caller. */
int hv_trans_cache_add(HvTransCache *c, const HvTransCacheEntry *e);

/* Find an entry matching all of va, pa, flags, gen and jit_gen. Returns its
   index, or -1 when there is no such entry (or the cache is empty). */
int hv_trans_cache_find(const HvTransCache *c, uint64_t va, uint64_t pa,
                        uint32_t flags, uint32_t gen, uint32_t jit_gen);

/* Write the cache to `path` (binary, magic + version + count + entries).
   Returns 0 on success, -1 on any I/O or validation failure. */
int hv_trans_cache_dump(const HvTransCache *c, const char *path);

/* Read `path` into `c`, replacing its contents. Validates magic, version and
   counts; returns 0 on success, -1 on any failure (the cache is left empty). */
int hv_trans_cache_load(HvTransCache *c, const char *path);

/* Env hook: a path the cache should use, from HV_TRANS_CACHE (or, failing
   that, HV_TRANS_CACHE_PATH / HV_CACHE_FILE). Returns NULL when none is set
   or the value is empty. */
const char *hv_trans_cache_env_path(void);

/* Env hook: a path to dump to (HV_TRANS_CACHE_DUMP, else HV_TRANS_CACHE). */
const char *hv_trans_cache_dump_env(void);

/* Env hook: a path to load from (HV_TRANS_CACHE_LOAD, else HV_TRANS_CACHE). */
const char *hv_trans_cache_load_env(void);

#endif /* HENGEVM_TRANS_CACHE_H */