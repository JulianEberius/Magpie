// Small reads placed inside, across and over page boundaries.
// Usage: pages /dev/rdiskN   (the IOCDMedia BSD name; readable by the console user)

#include <IOKit/storage/IOCDMediaBSDClient.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include "reference.h"
static void try(int fd, unsigned char *buf, uint32_t len, const char *what) {
    dk_cd_read_t rd = {0};
    rd.offset = 0; rd.sectorArea = kCDSectorAreaUser; rd.sectorType = kCDSectorTypeCDDA;
    rd.buffer = buf; rd.bufferLength = len;
    memset(buf, 0xEE, len);                     // so an untouched buffer can't pass
    int r = ioctl(fd, DKIOCCDREAD, &rd);
    if (r) printf("%-44s len %6u: %s\n", what, len, strerror(errno));
    else   printf("%-44s len %6u: ok, %s\n", what, len, data_verdict(fd, 0, buf, len / 2352));
}
int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s /dev/rdiskN\n", argv[0]); return 2; }
    int fd = open(argv[1], O_RDONLY);
    if (fd < 0) { perror("open"); return 1; }
    size_t pg = 16384;
    unsigned char *m = mmap(NULL, 8 * pg, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    memset(m, 0, 8 * pg);                       // fault pages in
    try(fd, m, 2352, "1 sector, page-aligned");
    try(fd, m + pg - 1000, 2352, "1 sector, straddling a page boundary");
    try(fd, m, 6 * 2352, "6 sectors (14112), page-aligned");
    try(fd, m + pg - 14112, 6 * 2352, "6 sectors, ending at a page boundary");
    try(fd, m + pg - 7000, 6 * 2352, "6 sectors, straddling");
    try(fd, m, 7 * 2352, "7 sectors (16464), page-aligned (2 pages)");
    return 0;
}
