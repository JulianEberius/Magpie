// Large TOC reads and multi-sector READ CD: where does the size limit start?
// Usage: bigreads /dev/rdiskN   (the IOCDMedia BSD name; readable by the console user)

#include <IOKit/storage/IOCDMediaBSDClient.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include "reference.h"
int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s /dev/rdiskN\n", argv[0]); return 2; }
    int fd = open(argv[1], O_RDONLY);
    if (fd < 0) { perror("open"); return 1; }
    unsigned lens[] = { 1024, 4096, 16384, 65534 };
    for (unsigned i = 0; i < 4; i++) {
        unsigned char *buf = malloc(65536);
        dk_cd_read_toc_t t = {0};
        t.format = 2; t.formatAsTime = 1; t.buffer = buf; t.bufferLength = lens[i];
        int r = ioctl(fd, DKIOCCDREADTOC, &t);
        printf("toc fmt2 len %5u: %s got=%u\n", lens[i], r ? strerror(errno) : "ok", t.bufferLength);
        free(buf);
    }
    unsigned secs[] = { 1, 8, 27, 28, 64, 400 };
    for (unsigned i = 0; i < 6; i++) {
        size_t n = (size_t)secs[i] * 2352;
        unsigned char *buf = malloc(n);
        dk_cd_read_t rd = {0};
        rd.offset = 0; rd.sectorArea = kCDSectorAreaUser; rd.sectorType = kCDSectorTypeCDDA;
        rd.buffer = buf; rd.bufferLength = (uint32_t)n;
        memset(buf, 0xEE, n);                   // so an untouched buffer can't pass
        int r = ioctl(fd, DKIOCCDREAD, &rd);
        printf("cdread %3u sectors (%7zu bytes): %s got=%u", secs[i], n, r ? strerror(errno) : "ok", rd.bufferLength);
        if (!r && rd.bufferLength == n)
            printf(", %s\n", data_verdict(fd, 0, buf, secs[i]));
        else
            printf("\n");
        free(buf);
    }
    return 0;
}
