// Reads the TOC in formats 0-2 and one audio sector through the CD ioctls.
// Usage: readtoc /dev/rdiskN   (the IOCDMedia BSD name; readable by the console user)

#include <IOKit/storage/IOCDMediaBSDClient.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static void dump(const unsigned char *b, int n) { for (int i = 0; i < n; i++) printf("%02x%s", b[i], (i % 16 == 15) ? "\n" : " "); printf("\n"); }

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s /dev/rdiskN\n", argv[0]); return 2; }
    int fd = open(argv[1], O_RDONLY);
    if (fd < 0) { perror("open"); return 1; }
    for (int fmt = 0; fmt <= 2; fmt++) {
        unsigned char buf[1024]; memset(buf, 0xEE, sizeof buf);
        dk_cd_read_toc_t t = {0};
        t.format = fmt; t.formatAsTime = 1; t.buffer = buf; t.bufferLength = sizeof buf;
        int r = ioctl(fd, DKIOCCDREADTOC, &t);
        printf("READTOC format %d: r=%d errno=%d (%s) len=%u\n", fmt, r, r ? errno : 0, r ? strerror(errno) : "ok", t.bufferLength);
        if (!r) dump(buf, t.bufferLength > 96 ? 96 : t.bufferLength);
    }
    unsigned char sec[2352];
    dk_cd_read_t rd = {0};
    rd.offset = 750ULL * 2352; rd.sectorArea = kCDSectorAreaUser; rd.sectorType = kCDSectorTypeCDDA;
    rd.buffer = sec; rd.bufferLength = sizeof sec;
    int r = ioctl(fd, DKIOCCDREAD, &rd);
    printf("CDREAD lba 750: r=%d errno=%d len=%u\n", r, r ? errno : 0, rd.bufferLength);
    if (!r) dump(sec, 32);
    close(fd);
    return 0;
}
