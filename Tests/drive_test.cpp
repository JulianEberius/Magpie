// Host-side checks for EmulatedDrive: the same code the dext runs, without
// loading a driver.
//
//   make -C Tests            build and run the checks
//   Tests/drive_test --expected DIR
//                            also write track01.pcm... (CD-DA, 16-bit LE stereo)

#include "../Driver/EmulatedDrive.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

using magpie::EmulatedDrive;
using magpie::ScsiResult;

static int failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static ScsiResult run(EmulatedDrive & d, std::vector<uint8_t> cdb, std::vector<uint8_t> * out = nullptr, size_t capacity = 0)
{
    cdb.resize(16);
    if (out) out->assign(capacity, 0xEE);
    ScsiResult r = d.execute(cdb.data(), out ? out->data() : nullptr, capacity);
    if (out) out->resize(r.length);
    return r;
}

static uint32_t be32(const uint8_t * p) { return ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }

int main(int argc, char ** argv)
{
    EmulatedDrive d;
    memset((void *)&d, 0, sizeof(d));          // as IONewZero does in the dext
    d.reset();

    std::vector<uint8_t> buf;

    // INQUIRY
    ScsiResult r = run(d, { 0x12, 0, 0, 0, 36, 0 }, &buf, 36);
    CHECK(r.status == 0 && buf.size() == 36);
    CHECK(buf[0] == 0x05 && buf[1] == 0x80);
    CHECK(memcmp(&buf[8], "Magpie  ", 8) == 0);

    // A disc is present from the start, and announced as new media.
    CHECK(run(d, { 0x00 }).status == 0);
    r = run(d, { 0x4A, 0x01, 0, 0, 0x10, 0, 0, 0, 8, 0 }, &buf, 8);
    CHECK(r.status == 0 && buf.size() == 8 && buf[4] == 2 && buf[5] == 0x02);
    r = run(d, { 0x4A, 0x01, 0, 0, 0x10, 0, 0, 0, 8, 0 }, &buf, 8);
    CHECK(buf[4] == 0);                         // reported once

    // GET CONFIGURATION: current profile CD-ROM
    r = run(d, { 0x46, 0, 0, 0, 0, 0, 0, 0x01, 0x00, 0 }, &buf, 256);
    CHECK(r.status == 0 && buf[6] == 0x00 && buf[7] == 0x08);

    // READ CAPACITY
    r = run(d, { 0x25 }, &buf, 8);
    CHECK(r.status == 0 && be32(&buf[0]) == 4499 && be32(&buf[4]) == 2048);

    // READ TOC format 0, LBA
    r = run(d, { 0x43, 0, 0, 0, 0, 0, 0, 0x03, 0x24, 0 }, &buf, 0x324);
    CHECK(r.status == 0 && buf.size() == 4 + 4 * 8);
    CHECK(buf[2] == 1 && buf[3] == 3);
    CHECK(buf[4 + 2] == 1 && be32(&buf[4 + 4]) == 0);
    CHECK(buf[12 + 2] == 2 && be32(&buf[12 + 4]) == 750);
    CHECK(buf[20 + 2] == 3 && be32(&buf[20 + 4]) == 2250);
    CHECK(buf[28 + 2] == 0xAA && be32(&buf[28 + 4]) == 4500);

    // READ TOC format 0, MSF: track 2 at 00:12:00 (750 + 150 frames)
    r = run(d, { 0x43, 0x02, 0, 0, 0, 0, 2, 0x03, 0x24, 0 }, &buf, 0x324);
    CHECK(r.status == 0 && buf.size() == 4 + 3 * 8);
    CHECK(buf[4 + 2] == 2 && buf[4 + 5] == 0 && buf[4 + 6] == 12 && buf[4 + 7] == 0);

    // READ TOC format 2 (full TOC): A0, A1, A2 and three tracks
    r = run(d, { 0x43, 0x02, 0x02, 0, 0, 0, 0, 0x03, 0x24, 0 }, &buf, 0x324);
    CHECK(r.status == 0 && buf.size() == 4 + 6 * 11);
    CHECK(((buf[0] << 8) | buf[1]) == (int)buf.size() - 2);
    CHECK(buf[4 + 3] == 0xA0 && buf[4 + 8] == 1);
    CHECK(buf[15 + 3] == 0xA1 && buf[15 + 8] == 3);
    CHECK(buf[26 + 3] == 0xA2 && buf[26 + 8] == 1 && buf[26 + 9] == 2 && buf[26 + 10] == 0); // 01:02:00
    CHECK(buf[37 + 3] == 1 && buf[37 + 8] == 0 && buf[37 + 9] == 2 && buf[37 + 10] == 0);    // 00:02:00

    // Allocation length smaller than the reply: truncated, length field intact
    r = run(d, { 0x43, 0, 0, 0, 0, 0, 0, 0x00, 0x04, 0 }, &buf, 0x324);
    CHECK(r.status == 0 && buf.size() == 4 && buf[1] == 34);

    // READ CD: 2 sectors of user data from LBA 750 (track 2)
    r = run(d, { 0xBE, 0x04, 0, 0, 0x02, 0xEE, 0, 0, 2, 0x10, 0 }, &buf, 2 * 2352);
    CHECK(r.status == 0 && buf.size() == 2 * 2352);
    std::vector<uint8_t> expected(2352);
    EmulatedDrive::generateSector(750, expected.data());
    CHECK(memcmp(buf.data(), expected.data(), 2352) == 0);
    CHECK(buf[0] == 0 && buf[1] == 0);           // a sine starts at zero

    // The tone really has the right frequency: 554 Hz -> 554 rising zero crossings per second
    {
        std::vector<uint8_t> second(75 * 2352);
        for (uint32_t i = 0; i < 75; i++) EmulatedDrive::generateSector(750 + i, &second[i * 2352]);
        int crossings = 0;
        int16_t prev = 0;
        for (size_t i = 0; i < 44100; i++) {
            const int16_t s = (int16_t)(second[i * 4] | (second[i * 4 + 1] << 8));
            if (prev < 0 && s >= 0) crossings++;
            prev = s;
        }
        CHECK(crossings >= 553 && crossings <= 554);
    }

    // READ CD with C2 pointers and formatted Q
    r = run(d, { 0xBE, 0, 0, 0, 0, 0, 0, 0, 1, 0x12, 0x02 }, &buf, 4096);
    CHECK(r.status == 0 && buf.size() == 2352 + 294 + 16);
    CHECK(buf[2352 + 294] == 0x01 && buf[2352 + 294 + 1] == 0x01 && buf[2352 + 294 + 2] == 0x01);
    CHECK(buf[2352 + 294 + 7] == 0x00 && buf[2352 + 294 + 8] == 0x02); // abs 00:02:00 in BCD

    // READ CD MSF of the same sector
    r = run(d, { 0xB9, 0, 0, 0, 2, 0, 0, 2, 1, 0x10, 0 }, &buf, 2352);
    CHECK(r.status == 0 && buf.size() == 2352);

    // Out of range, data reads, unknown opcodes
    CHECK(run(d, { 0xBE, 0, 0, 0, 0x11, 0x94, 0, 0, 1, 0x10, 0 }, &buf, 2352).status == 2);   // LBA 4500
    r = run(d, { 0x28, 0, 0, 0, 0, 0, 0, 0, 1, 0 }, &buf, 2048);
    CHECK(r.status == 2 && r.sense[2] == 5 && r.sense[12] == 0x64);
    CHECK(run(d, { 0xFF }).sense[12] == 0x20);

    // Eject is refused while removal is prevented, then works
    run(d, { 0x1E, 0, 0, 0, 1, 0 });
    CHECK(run(d, { 0x1B, 0, 0, 0, 0x02, 0 }).status == 2);
    run(d, { 0x1E, 0, 0, 0, 0, 0 });
    CHECK(run(d, { 0x1B, 0, 0, 0, 0x02, 0 }).status == 0);
    r = run(d, { 0x00 });
    CHECK(r.status == 2 && r.sense[2] == 2 && r.sense[12] == 0x3A);
    r = run(d, { 0x4A, 0x01, 0, 0, 0x10, 0, 0, 0, 8, 0 }, &buf, 8);
    CHECK(buf[4] == 3 && buf[5] == 0);          // MediaRemoval, no medium

    // Load again: one unit attention, then ready
    CHECK(run(d, { 0x1B, 0, 0, 0, 0x03, 0 }).status == 0);
    r = run(d, { 0x00 });
    CHECK(r.status == 2 && r.sense[2] == 6 && r.sense[12] == 0x28);
    CHECK(run(d, { 0x00 }).status == 0);

    // After an eject the disc comes back by itself on the third poll
    CHECK(run(d, { 0x1B, 0, 0, 0, 0x02, 0 }).status == 0);
    CHECK(run(d, { 0x00 }).sense[12] == 0x3A);
    CHECK(run(d, { 0x00 }).sense[12] == 0x3A);
    r = run(d, { 0x00 });
    CHECK(r.status == 2 && r.sense[2] == 6 && r.sense[12] == 0x28);
    CHECK(run(d, { 0x00 }).status == 0);
    r = run(d, { 0x4A, 0x01, 0, 0, 0x10, 0, 0, 0, 8, 0 }, &buf, 8);
    CHECK(buf[4] == 2 && buf[5] == 0x02);

    if (argc == 3 && strcmp(argv[1], "--expected") == 0) {
        for (uint32_t t = 0; t < EmulatedDrive::kTrackCount; t++) {
            char path[1024];
            snprintf(path, sizeof(path), "%s/track%02u.pcm", argv[2], t + 1);
            FILE * f = fopen(path, "wb");
            if (!f) { perror(path); return 2; }
            uint8_t sector[2352];
            for (uint32_t lba = EmulatedDrive::kTrackStart[t]; lba < EmulatedDrive::kTrackStart[t + 1]; lba++) {
                EmulatedDrive::generateSector(lba, sector);
                fwrite(sector, 1, sizeof(sector), f);
            }
            fclose(f);
            printf("wrote %s\n", path);
        }
    }

    printf(failures ? "%d check(s) failed\n" : "all checks passed\n", failures);
    return failures ? 1 : 0;
}
