/* Lists every image path in a dyld shared cache's imagesText table, so dscextract's
   needle can be chosen from what is actually there. Same parsing as extract.c. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include "dyld_cache_format.h"

int main(int argc, char **argv) {
    if (argc != 2) { fprintf(stderr, "usage: %s <cacheFile>\n", argv[0]); return 2; }
    int fd = open(argv[1], O_RDONLY);
    if (fd < 0) { perror("open"); return 1; }
    struct stat st;
    fstat(fd, &st);
    char *m = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (m == MAP_FAILED) { perror("mmap"); return 1; }
    struct dyld_cache_header *h = (struct dyld_cache_header *)m;
    struct dyld_cache_image_text_info *infos =
        (struct dyld_cache_image_text_info *)(m + h->imagesTextOffset);
    for (uint64_t i = 0; i < h->imagesTextCount; i++)
        printf("%s\n", (const char *)m + infos[i].pathOffset);
    return 0;
}
