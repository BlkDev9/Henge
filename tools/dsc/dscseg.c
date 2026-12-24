// dscseg: pulls one image's chosen segment out of the macOS dyld shared cache —
// dscextract only reaches __TEXT, and DFRDisplay's match dictionary lives in
// __DATA_CONST's CFString structs. Same parsing as extract.c.
//   clang -o dscseg dscseg.c
//   dscseg <cacheDir> <cacheName> <path-substring> <segment-name> <outFile>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include "dyld_cache_format.h"
#include <mach-o/loader.h>

static uint8_t *mapFile(const char *path, size_t *sizeOut) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) { perror(path); return NULL; }
    struct stat st;
    fstat(fd, &st);
    uint8_t *m = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (m == MAP_FAILED) { perror("mmap"); return NULL; }
    *sizeOut = st.st_size;
    return m;
}

int main(int argc, char **argv) {
    if (argc != 6) { fprintf(stderr, "usage: %s <cacheDir> <cacheName> <path-substring> <segment> <outFile>\n", argv[0]); return 2; }
    const char *dir = argv[1], *name = argv[2], *needle = argv[3], *segName = argv[4], *outPath = argv[5];

    char mainPath[4096];
    snprintf(mainPath, sizeof(mainPath), "%s/%s", dir, name);
    size_t mainSize = 0;
    uint8_t *mainFile = mapFile(mainPath, &mainSize);
    if (!mainFile) return 1;
    struct dyld_cache_header *h = (struct dyld_cache_header *)mainFile;

    struct dyld_cache_image_text_info *infos = (struct dyld_cache_image_text_info *)(mainFile + h->imagesTextOffset);
    struct dyld_cache_image_text_info *found = NULL;
    for (uint64_t i = 0; i < h->imagesTextCount; i++) {
        const char *p = (const char *)mainFile + infos[i].pathOffset;
        if (strstr(p, needle)) { found = &infos[i]; printf("found: %s load 0x%llx text %u bytes\n", p, (unsigned long long)infos[i].loadAddress, infos[i].textSegmentSize); break; }
    }
    if (!found) { fprintf(stderr, "image not found: %s\n", needle); return 1; }
    uint64_t load = found->loadAddress;

    struct dyld_subcache_entry *subs = (struct dyld_subcache_entry *)(mainFile + h->subCacheArrayOffset);
    int index = -1;
    for (uint32_t i = 0; i < h->subCacheArrayCount; i++) {
        uint64_t base = h->sharedRegionStart + subs[i].cacheVMOffset;
        uint64_t next = (i + 1 < h->subCacheArrayCount) ? h->sharedRegionStart + subs[i + 1].cacheVMOffset : ~0ull;
        if (load >= base && load < next) { index = (int)i; break; }
    }
    if (index < 0) { fprintf(stderr, "no subcache covers 0x%llx\n", (unsigned long long)load); return 1; }

    char subPath[4096];
    snprintf(subPath, sizeof(subPath), "%s/%s%s", dir, name, subs[index].fileSuffix);
    size_t subSize = 0;
    uint8_t *sub = mapFile(subPath, &subSize);
    if (!sub) return 1;
    struct dyld_cache_header *sh = (struct dyld_cache_header *)sub;
    struct dyld_cache_mapping_and_slide_info *ms = (struct dyld_cache_mapping_and_slide_info *)(sub + sh->mappingWithSlideOffset);

    // read the image's mapped Mach-O header: what the cache holds at load
    uint8_t *mh = NULL;
    for (uint32_t i = 0; i < sh->mappingWithSlideCount; i++) {
        uint64_t a = ms[i].address, z = a + ms[i].size;
        if (load >= a && load < z) { mh = sub + ms[i].fileOffset + (load - a); break; }
    }
    if (!mh) { fprintf(stderr, "image header not mapped\n"); return 1; }
    struct mach_header_64 *hdr = (struct mach_header_64 *)mh;
    if (hdr->magic != MH_MAGIC_64) { fprintf(stderr, "no mach header at 0x%llx (magic 0x%x)\n", (unsigned long long)load, hdr->magic); return 1; }

    uint8_t *cmd = mh + sizeof(struct mach_header_64);
    uint64_t segAddr = 0, segSize = 0;
    for (uint32_t i = 0; i < hdr->ncmds; i++) {
        struct load_command *lc = (struct load_command *)cmd;
        if (lc->cmd == LC_SEGMENT_64) {
            struct segment_command_64 *sg = (struct segment_command_64 *)cmd;
            if (!strcmp(sg->segname, segName)) {
                segAddr = sg->vmaddr; segSize = sg->vmsize;
                printf("segment %s: vmaddr 0x%llx vmsize 0x%llx (load 0x%llx)\n", segName,
                       (unsigned long long)sg->vmaddr, (unsigned long long)sg->vmsize, (unsigned long long)load);
            }
        }
        cmd += lc->cmdsize;
    }
    if (!segSize) { fprintf(stderr, "segment %s not found\n", segName); return 1; }

    uint64_t written = 0;
    FILE *out = fopen(outPath, "wb");
    if (!out) { perror(outPath); return 1; }
    /* the segment's vmaddr is the cache's own layout: on this cache format the
       segments live in different subcaches than the image's __TEXT does, so the
       dump walks every subcache until one covers the range. */
    for (uint32_t s = 0; s < h->subCacheArrayCount && written < segSize; s++) {
        uint64_t base = h->sharedRegionStart + subs[s].cacheVMOffset;
        uint64_t next = (s + 1 < h->subCacheArrayCount) ? h->sharedRegionStart + subs[s + 1].cacheVMOffset : ~0ull;
        if (segAddr >= next || segAddr + segSize <= base) continue;
        char segSubPath[4096];
        snprintf(segSubPath, sizeof(segSubPath), "%s/%s%s", dir, name, subs[s].fileSuffix);
        size_t segSubSize = 0;
        uint8_t *segSub = mapFile(segSubPath, &segSubSize);
        if (!segSub) return 1;
        struct dyld_cache_header *ssh = (struct dyld_cache_header *)segSub;
        struct dyld_cache_mapping_and_slide_info *sms =
            (struct dyld_cache_mapping_and_slide_info *)(segSub + ssh->mappingWithSlideOffset);
        for (uint32_t i = 0; i < ssh->mappingWithSlideCount; i++) {
            uint64_t a = sms[i].address, z = a + sms[i].size;
            uint64_t lo = segAddr > a ? segAddr : a, hi = (segAddr + segSize) < z ? (segAddr + segSize) : z;
            if (hi <= lo) continue;
            fwrite(segSub + sms[i].fileOffset + (lo - a), 1, hi - lo, out);
            written += hi - lo;
        }
        munmap(segSub, segSubSize);
    }
    fclose(out);
    printf("wrote %llu of %llu bytes to %s\n", (unsigned long long)written, (unsigned long long)segSize, outPath);
    return written == segSize ? 0 : 3;
}
