// dscextract: pulls one image's __TEXT out of the macOS dyld shared cache, so private
// framework code (DFRDisplay, DFRFoundation, ...) can be inspected on a machine whose
// sandbox forbids reading the frameworks. Uses Apple's own dyld_cache_format.h.
//   clang -o dscextract extract.c
//   dscextract <cacheDir> <cacheName> <path-substring> <outFile>
// cacheDir holds dyld_shared_cache_arm64e(.NN...); cacheName e.g. dyld_shared_cache_arm64e.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include "dyld_cache_format.h"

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
    if (argc != 5) { fprintf(stderr, "usage: %s <cacheDir> <cacheName> <path-substring> <outFile>\n", argv[0]); return 2; }
    const char *dir = argv[1], *name = argv[2], *needle = argv[3], *outPath = argv[4];

    char mainPath[4096];
    snprintf(mainPath, sizeof(mainPath), "%s/%s", dir, name);
    size_t mainSize = 0;
    uint8_t *mainFile = mapFile(mainPath, &mainSize);
    if (!mainFile) return 1;
    struct dyld_cache_header *h = (struct dyld_cache_header *)mainFile;
    printf("magic %.11s, sharedRegionStart 0x%llx\n", h->magic, (unsigned long long)h->sharedRegionStart);

    // the image: imagesTextOffset -> dyld_cache_image_text_info entries
    struct dyld_cache_image_text_info *infos = (struct dyld_cache_image_text_info *)(mainFile + h->imagesTextOffset);
    struct dyld_cache_image_text_info *found = NULL;
    for (uint64_t i = 0; i < h->imagesTextCount; i++) {
        const char *p = (const char *)mainFile + infos[i].pathOffset;
        if (strstr(p, needle)) { found = &infos[i]; printf("found: %s load 0x%llx text %u bytes\n", p, (unsigned long long)infos[i].loadAddress, infos[i].textSegmentSize); break; }
    }
    if (!found) { fprintf(stderr, "image not found: %s\n", needle); return 1; }
    uint64_t load = found->loadAddress, textBytes = found->textSegmentSize;

    // which subcache holds it: subCacheArrayOffset -> dyld_subcache_entry, VM order
    struct dyld_subcache_entry *subs = (struct dyld_subcache_entry *)(mainFile + h->subCacheArrayOffset);
    int index = -1;
    for (uint32_t i = 0; i < h->subCacheArrayCount; i++) {
        uint64_t base = h->sharedRegionStart + subs[i].cacheVMOffset;
        uint64_t next = (i + 1 < h->subCacheArrayCount) ? h->sharedRegionStart + subs[i + 1].cacheVMOffset : ~0ull;
        if (load >= base && load < next) { index = (int)i; printf("subcache %d '%s' base 0x%llx\n", i, subs[i].fileSuffix, (unsigned long long)base); break; }
    }
    if (index < 0) { fprintf(stderr, "no subcache covers 0x%llx\n", (unsigned long long)load); return 1; }

    char subPath[4096];
    snprintf(subPath, sizeof(subPath), "%s/%s%s", dir, name, subs[index].fileSuffix);
    size_t subSize = 0;
    uint8_t *sub = mapFile(subPath, &subSize);
    if (!sub) return 1;
    struct dyld_cache_header *sh = (struct dyld_cache_header *)sub;
    uint64_t subBase = h->sharedRegionStart + subs[index].cacheVMOffset;

    // the subcache's own mapping list turns a VM address into a file offset
    struct dyld_cache_mapping_and_slide_info *ms = (struct dyld_cache_mapping_and_slide_info *)(sub + sh->mappingWithSlideOffset);
    uint64_t written = 0;
    FILE *out = fopen(outPath, "wb");
    if (!out) { perror(outPath); return 1; }
    for (uint32_t i = 0; i < sh->mappingWithSlideCount; i++) {
        uint64_t a = ms[i].address, z = ms[i].address + ms[i].size;
        uint64_t lo = load > a ? load : a, hi = (load + textBytes) < z ? (load + textBytes) : z;
        if (hi <= lo) continue;
        uint8_t *src = sub + ms[i].fileOffset + (lo - a);
        fwrite(src, 1, hi - lo, out);
        written += hi - lo;
        printf("mapping %u: 0x%llx..0x%llx file 0x%llx -> %llu bytes\n", i, (unsigned long long)a, (unsigned long long)z,
               (unsigned long long)ms[i].fileOffset, (unsigned long long)(hi - lo));
        (void)subBase;
    }
    fclose(out);
    printf("wrote %llu of %llu bytes to %s\n", (unsigned long long)written, (unsigned long long)textBytes, outPath);
    return written == textBytes ? 0 : 3;
}
