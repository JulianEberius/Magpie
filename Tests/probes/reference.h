// Shared by the probes: judges the bytes a read returned, not only its status.
// A status of "ok" is not enough. A transfer that the kernel double-buffers
// succeeds but returns zeros (README, finding 3).

#include <IOKit/storage/IOCDMediaBSDClient.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

// Compares `sectors` CD-DA sectors in buf, read from sector `first`, with
// reference reads: one sector at a time into a page-aligned buffer. That is
// the one kind of transfer known to carry the drive's data unchanged.
static const char *data_verdict(int fd, uint64_t first, const unsigned char *buf, unsigned sectors) {
    static unsigned char *ref;
    static char text[80];
    if (!ref && posix_memalign((void **)&ref, (size_t)getpagesize(), 2352)) return "no memory for the reference read";
    unsigned wrong = 0, zero = 0;
    for (unsigned s = 0; s < sectors; s++) {
        const unsigned char *got = buf + (size_t)s * 2352;
        dk_cd_read_t rd = {0};
        rd.offset = (first + s) * 2352; rd.sectorArea = kCDSectorAreaUser; rd.sectorType = kCDSectorTypeCDDA;
        rd.buffer = ref; rd.bufferLength = 2352;
        if (ioctl(fd, DKIOCCDREAD, &rd) || rd.bufferLength != 2352) return "reference read failed";
        if (memcmp(ref, got, 2352)) {
            size_t i = 0;
            while (i < 2352 && got[i] == 0) i++;
            wrong++;
            zero += i == 2352;
        }
    }
    if (!wrong) return "data ok";
    snprintf(text, sizeof text, "DATA WRONG in %u of %u sectors (%u all zero)", wrong, sectors, zero);
    return text;
}
