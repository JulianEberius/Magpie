// Full/basic/session TOC reads with tiny buffers (2-8 bytes), LBA and MSF.
// Usage: tocsizes /dev/rdiskN   (the IOCDMedia BSD name; readable by the console user)

#include <IOKit/storage/IOCDMediaBSDClient.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s /dev/rdiskN\n", argv[0]); return 2; }
    int fd = open(argv[1], O_RDONLY);
    if (fd < 0) { perror("open"); return 1; }
    unsigned lens[] = { 2, 4, 6, 8 };
    for (int fmt = 0; fmt <= 2; fmt++)
        for (unsigned i = 0; i < 4; i++) {
            for (int msf = 0; msf <= 1; msf++) {
                unsigned char buf[64]; memset(buf, 0xEE, sizeof buf);
                dk_cd_read_toc_t t = {0};
                t.format = fmt; t.formatAsTime = msf; t.buffer = buf; t.bufferLength = lens[i];
                int r = ioctl(fd, DKIOCCDREADTOC, &t);
                printf("fmt %d msf %d len %u: %s got=%u\n", fmt, msf, lens[i], r ? strerror(errno) : "ok", t.bufferLength);
            }
        }
    return 0;
}
