#include "EmulatedDrive.h"

#include <string.h>

namespace magpie {

namespace {

constexpr uint32_t kSampleRate = 44100;
constexpr double   kAmplitude  = 8000.0;   // about -12 dBFS
constexpr uint32_t kLeadOut    = EmulatedDrive::kTrackStart[EmulatedDrive::kTrackCount];
constexpr uint8_t  kReinsertAfterPolls = 3;

// One full sine period sampled at 44100 points: sample n of a tone of f Hz is
// gSine[(n * f) % 44100], which is exact and needs no libm in the dext.
int16_t gSine[kSampleRate];
bool    gSineReady;

double sinePoly(double x)       // sin(x) for x in [-pi/2, pi/2], error < 1e-9
{
    const double x2 = x * x;
    double term = x, sum = x;
    for (int k = 1; k <= 7; k++) {
        term *= -x2 / ((2 * k) * (2 * k + 1));
        sum += term;
    }
    return sum;
}

void buildSineTable()
{
    const double pi = 3.14159265358979323846;
    for (uint32_t i = 0; i < kSampleRate; i++) {
        double x = 2.0 * pi * i / kSampleRate;      // [0, 2pi)
        if (x > pi) x -= 2.0 * pi;                  // (-pi, pi]
        if (x > pi / 2) x = pi - x;                 // fold into [-pi/2, pi/2]
        else if (x < -pi / 2) x = -pi - x;
        const double v = kAmplitude * sinePoly(x);
        gSine[i] = (int16_t)(v < 0 ? v - 0.5 : v + 0.5);
    }
    gSineReady = true;
}

uint16_t be16(const uint8_t * p) { return (uint16_t)((p[0] << 8) | p[1]); }
uint32_t be24(const uint8_t * p) { return ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2]; }
uint32_t be32(const uint8_t * p) { return ((uint32_t)be16(p) << 16) | be16(p + 2); }
void put16(uint8_t * p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
void put32(uint8_t * p, uint32_t v) { put16(p, v >> 16); put16(p + 2, v); }
uint8_t bcd(uint32_t v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); }

struct MSF { uint8_t m, s, f; };
MSF toMSF(uint32_t frames) { return { (uint8_t)(frames / 4500), (uint8_t)(frames / 75 % 60), (uint8_t)(frames % 75) }; }
MSF lbaToMSF(uint32_t lba) { return toMSF(lba + 150); }

// A TOC address: MSF (0, M, S, F) or a big-endian LBA.
void putAddress(uint8_t * p, uint32_t lba, bool msf)
{
    if (msf) {
        const MSF a = lbaToMSF(lba);
        p[0] = 0; p[1] = a.m; p[2] = a.s; p[3] = a.f;
    } else {
        put32(p, lba);
    }
}

uint32_t trackOf(uint32_t lba)  // 0-based track index for an LBA inside the program area
{
    uint32_t t = 0;
    while (t + 1 < EmulatedDrive::kTrackCount && lba >= EmulatedDrive::kTrackStart[t + 1]) t++;
    return t;
}

uint16_t crc16Q(const uint8_t * p, size_t n)   // CRC-16/CCITT over Q, stored inverted
{
    uint16_t crc = 0;
    for (size_t i = 0; i < n; i++) {
        crc ^= (uint16_t)(p[i] << 8);
        for (int b = 0; b < 8; b++) crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
    }
    return (uint16_t)~crc;
}

void formattedQ(uint32_t lba, uint8_t * q)      // 16 bytes: Q sub-channel (12) + 4 pad
{
    const uint32_t t = trackOf(lba);
    const MSF rel = toMSF(lba - EmulatedDrive::kTrackStart[t]);
    const MSF abs = lbaToMSF(lba);
    memset(q, 0, 16);
    q[0] = 0x01;                                // control 0 (audio), ADR 1 (position)
    q[1] = bcd(t + 1);
    q[2] = bcd(1);                              // index 1
    q[3] = bcd(rel.m); q[4] = bcd(rel.s); q[5] = bcd(rel.f);
    q[7] = bcd(abs.m); q[8] = bcd(abs.s); q[9] = bcd(abs.f);
    put16(q + 10, crc16Q(q, 10));
}

// Builds a small reply in a scratch buffer; the caller copies at most the
// allocation length and the buffer capacity.
struct Small {
    uint8_t  b[512];
    uint32_t n = 0;
};

} // namespace

void EmulatedDrive::reset()
{
    if (!gSineReady) buildSineTable();
    present = true;                 // the disc is in the drive from the start
    removalPrevented = false;
    unitAttention = false;
    pendingEvent = 2;               // NewMedia
    noDisc = false;
}

void EmulatedDrive::setDiscAvailable(bool available)
{
    noDisc = !available;
    if (!available) {
        present = false; removalPrevented = false; pendingEvent = 3;   // MediaRemoval
    } else if (!present) {
        present = true; unitAttention = true; pendingEvent = 2;        // NewMedia
    }
}

void EmulatedDrive::generateSector(uint32_t lba, uint8_t * out)
{
    if (!gSineReady) buildSineTable();
    const uint32_t t = trackOf(lba);
    const uint64_t f = kTrackFrequency[t];
    const uint64_t n0 = (uint64_t)(lba - kTrackStart[t]) * kSamplesPerSector;
    for (uint32_t i = 0; i < kSamplesPerSector; i++) {
        const int16_t s = gSine[((n0 + i) * f) % kSampleRate];
        out[i * 4 + 0] = (uint8_t)s;
        out[i * 4 + 1] = (uint8_t)((uint16_t)s >> 8);
        out[i * 4 + 2] = out[i * 4 + 0];
        out[i * 4 + 3] = out[i * 4 + 1];
    }
}

ScsiResult EmulatedDrive::execute(const uint8_t * cdb, uint8_t * data, size_t capacity)
{
    ScsiResult r;
    auto fail = [&r](uint8_t key, uint8_t asc, uint8_t ascq) {
        r.status = 0x02;
        r.length = 0;
        memset(r.sense, 0, sizeof(r.sense));
        r.sense[0] = 0x70;
        r.sense[2] = key;
        r.sense[7] = 10;
        r.sense[12] = asc;
        r.sense[13] = ascq;
        r.senseLength = sizeof(r.sense);
        return r;
    };
    auto reply = [&r, data, capacity](const Small & s, uint32_t allocation) {
        uint32_t n = s.n;
        if (n > allocation) n = allocation;
        if (n > capacity) n = (uint32_t)capacity;
        if (n && data) memcpy(data, s.b, n);
        r.length = data ? n : 0;
        return r;
    };
    auto needMedium = [this]() { return present; };

    Small s;
    const uint8_t op = cdb[0];

    switch (op) {
    case 0x00: // TEST UNIT READY
        // Test aid: a few polls after an eject the disc is "inserted" again,
        // so `diskutil eject` re-runs media detection without a reload.
        if (!present && !noDisc && ++pollsSinceEject >= kReinsertAfterPolls) {
            present = true; unitAttention = true; pendingEvent = 2;
        }
        if (!present) return fail(0x02, 0x3A, 0x00);
        if (unitAttention) { unitAttention = false; return fail(0x06, 0x28, 0x00); }
        return r;

    case 0x03: // REQUEST SENSE (autosense is used, so this is rarely called)
        s.b[0] = 0x70; s.b[7] = 10;
        if (!present) { s.b[2] = 0x02; s.b[12] = 0x3A; }
        s.n = 18;
        return reply(s, cdb[4]);

    case 0x12: { // INQUIRY
        if (cdb[1] & 0x01) return fail(0x05, 0x24, 0x00);   // no VPD pages
        memset(s.b, 0, 36);
        s.b[0] = 0x05;            // CD/DVD device
        s.b[1] = 0x80;            // removable
        s.b[2] = 0x05;            // SPC-3
        s.b[3] = 0x02;
        s.b[4] = 36 - 5;
        memcpy(s.b + 8,  "Magpie  ", 8);
        memcpy(s.b + 16, "Virtual CD-ROM  ", 16);
        memcpy(s.b + 32, "0.2 ", 4);
        s.n = 36;
        return reply(s, be16(cdb + 3));
    }

    case 0x1B: { // START STOP UNIT
        const bool loej = cdb[4] & 0x02, start = cdb[4] & 0x01;
        if (loej && !start) {
            if (removalPrevented) return fail(0x05, 0x53, 0x02);
            if (present) { present = false; pendingEvent = 3; }   // MediaRemoval
            pollsSinceEject = 0;
        } else if (loej && start && !present && !noDisc) {
            present = true; unitAttention = true; pendingEvent = 2; // NewMedia
        }
        return r;
    }

    case 0x1E: // PREVENT ALLOW MEDIUM REMOVAL
        removalPrevented = cdb[4] & 0x01;
        return r;

    case 0x25: // READ CAPACITY
        if (!needMedium()) return fail(0x02, 0x3A, 0x00);
        put32(s.b, kLeadOut - 1);
        put32(s.b + 4, 2048);
        s.n = 8;
        return reply(s, 8);

    case 0x28: case 0xA8: // READ (10) / READ (12): no data sectors on an audio disc
        if (!needMedium()) return fail(0x02, 0x3A, 0x00);
        return fail(0x05, 0x64, 0x00);                     // illegal mode for this track

    case 0x35: case 0xBB: // SYNCHRONIZE CACHE, SET CD SPEED
        return r;

    case 0x42: { // READ SUB-CHANNEL
        if (!needMedium()) return fail(0x02, 0x3A, 0x00);
        const bool msf = cdb[1] & 0x02, subQ = cdb[2] & 0x40;
        const uint8_t format = cdb[3];
        memset(s.b, 0, 24);
        s.b[1] = 0x15;            // audio status: none
        uint32_t len = 0;
        if (subQ) {
            uint8_t * d = s.b + 4;
            d[0] = format;
            if (format == 1) {        // current position: at the start of track 1
                d[1] = 0x10; d[2] = 1; d[3] = 1;
                putAddress(d + 4, 0, msf);
                len = 12;
            } else if (format == 2) { // media catalog number: not present
                len = 20;
            } else if (format == 3) { // ISRC of track cdb[6]: not present
                d[1] = 0x10; d[2] = cdb[6];
                len = 20;
            } else {
                return fail(0x05, 0x24, 0x00);
            }
        }
        put16(s.b + 2, len);
        s.n = 4 + len;
        return reply(s, be16(cdb + 7));
    }

    case 0x43: { // READ TOC/PMA/ATIP
        if (!needMedium()) return fail(0x02, 0x3A, 0x00);
        const bool msf = cdb[1] & 0x02;
        uint8_t format = cdb[2] & 0x0F;
        if (format == 0 && (cdb[9] >> 6)) format = cdb[9] >> 6;   // old-style format field
        uint8_t * p = s.b + 4;
        if (format == 0) {
            const uint8_t first = cdb[6];
            if (first > kTrackCount && first != 0xAA) return fail(0x05, 0x24, 0x00);
            for (uint32_t t = 0; t < kTrackCount; t++) {
                if (t + 1 < first) continue;
                p[0] = 0; p[1] = 0x10; p[2] = (uint8_t)(t + 1); p[3] = 0;
                putAddress(p + 4, kTrackStart[t], msf);
                p += 8;
            }
            p[0] = 0; p[1] = 0x10; p[2] = 0xAA; p[3] = 0;
            putAddress(p + 4, kLeadOut, msf);
            p += 8;
            s.b[2] = 1; s.b[3] = kTrackCount;
        } else if (format == 1) {     // session info
            p[0] = 0; p[1] = 0x10; p[2] = 1; p[3] = 0;
            putAddress(p + 4, 0, msf);
            p += 8;
            s.b[2] = 1; s.b[3] = 1;
        } else if (format == 2) {     // full TOC (what IOCDMedia caches)
            auto entry = [&p](uint8_t point, uint8_t pm, uint8_t ps, uint8_t pf) {
                const uint8_t d[11] = { 1, 0x10, 0, point, 0, 0, 0, 0, pm, ps, pf };
                memcpy(p, d, 11);
                p += 11;
            };
            const MSF out = lbaToMSF(kLeadOut);
            entry(0xA0, 1, 0x00, 0);                         // first track, CD-DA disc
            entry(0xA1, kTrackCount, 0, 0);                  // last track
            entry(0xA2, out.m, out.s, out.f);                // lead-out
            for (uint32_t t = 0; t < kTrackCount; t++) {
                const MSF a = lbaToMSF(kTrackStart[t]);
                entry((uint8_t)(t + 1), a.m, a.s, a.f);
            }
            s.b[2] = 1; s.b[3] = 1;
        } else {
            return fail(0x05, 0x24, 0x00);                   // no ATIP, PMA or CD-Text
        }
        s.n = (uint32_t)(p - s.b);
        put16(s.b, s.n - 2);
        return reply(s, be16(cdb + 7));
    }

    case 0x46: { // GET CONFIGURATION
        const uint8_t rt = cdb[1] & 0x03;
        const uint16_t start = be16(cdb + 2);
        uint8_t * p = s.b + 8;
        auto feature = [&](uint16_t code, uint8_t flags, const uint8_t * body, uint8_t len) {
            if (rt == 2 ? code != start : code < start) return;
            if (rt == 1 && !(flags & 0x01)) return;           // current features only
            put16(p, code);
            p[2] = flags;                                     // version << 2 | persistent << 1 | current
            p[3] = len;
            memcpy(p + 4, body, len);
            p += 4 + len;
        };
        const uint8_t cur = present ? 0x01 : 0x00;
        const uint8_t profiles[] = { 0x00, 0x08, cur, 0x00 };           // CD-ROM
        const uint8_t core[] = { 0x00, 0x00, 0x00, 0x01, 0x00, 0, 0, 0 }; // SCSI
        const uint8_t removable[] = { 0x29, 0, 0, 0 };                  // tray, eject, lock
        const uint8_t cdRead[] = { 0x02, 0, 0, 0 };                     // C2 flags
        feature(0x0000, 0x03, profiles, sizeof(profiles));
        feature(0x0001, 0x07, core, sizeof(core));
        feature(0x0003, 0x03, removable, sizeof(removable));
        feature(0x001E, (uint8_t)(0x08 | cur), cdRead, sizeof(cdRead));
        s.n = (uint32_t)(p - s.b);
        memset(s.b, 0, 8);
        put32(s.b, s.n - 4);
        put16(s.b + 6, present ? 0x0008 : 0x0000);
        return reply(s, be16(cdb + 7));
    }

    case 0x4A: { // GET EVENT STATUS NOTIFICATION
        if (!(cdb[1] & 0x01)) return fail(0x05, 0x24, 0x00);   // polled only
        if (!(cdb[4] & 0x10)) {                                 // media class not requested
            put16(s.b, 2); s.b[2] = 0x80; s.b[3] = 0x10;
            s.n = 4;
            return reply(s, be16(cdb + 7));
        }
        put16(s.b, 6);
        s.b[2] = 0x04;            // media class
        s.b[3] = 0x10;
        s.b[4] = pendingEvent;
        s.b[5] = present ? 0x02 : 0x00;
        s.b[6] = 0; s.b[7] = 0;
        pendingEvent = 0;
        s.n = 8;
        return reply(s, be16(cdb + 7));
    }

    case 0x51: // READ DISC INFORMATION
        if (!needMedium()) return fail(0x02, 0x3A, 0x00);
        memset(s.b, 0, 34);
        put16(s.b, 32);
        s.b[2] = 0x0E;            // last session complete, disc complete
        s.b[3] = 1;               // first track
        s.b[4] = 1;               // sessions
        s.b[5] = 1;               // first track in last session
        s.b[6] = kTrackCount;     // last track in last session
        s.b[8] = 0x00;            // CD-DA or CD-ROM
        memset(s.b + 16, 0xFF, 8);
        s.n = 34;
        return reply(s, be16(cdb + 7));

    case 0x52: { // READ TRACK INFORMATION
        if (!needMedium()) return fail(0x02, 0x3A, 0x00);
        const uint32_t addr = be32(cdb + 2);
        uint32_t t;
        switch (cdb[1] & 0x03) {
        case 0: if (addr >= kLeadOut) return fail(0x05, 0x21, 0x00); t = trackOf(addr); break;
        case 1: if (addr < 1 || addr > kTrackCount) return fail(0x05, 0x24, 0x00); t = addr - 1; break;
        default: return fail(0x05, 0x24, 0x00);
        }
        memset(s.b, 0, 36);
        put16(s.b, 34);
        s.b[2] = (uint8_t)(t + 1);
        s.b[3] = 1;
        s.b[6] = 0x0F;
        put32(s.b + 8, kTrackStart[t]);
        put32(s.b + 24, kTrackStart[t + 1] - kTrackStart[t]);
        s.n = 36;
        return reply(s, be16(cdb + 7));
    }

    case 0x5A: { // MODE SENSE (10)
        const uint8_t page = cdb[2] & 0x3F;
        if (page != 0x2A && page != 0x3F) return fail(0x05, 0x24, 0x00);
        memset(s.b, 0, 30);
        put16(s.b, 30 - 2);
        uint8_t * pg = s.b + 8;
        pg[0] = 0x2A;
        pg[1] = 20;
        pg[2] = 0x03;             // reads CD-R, CD-RW
        pg[5] = 0x13;             // CD-DA commands, stream accurate, C2 pointers
        pg[6] = 0x29;             // tray, eject, lock
        put16(pg + 8, 7056);      // max read speed, kB/s (40x)
        put16(pg + 14, 7056);     // current read speed
        s.n = 30;
        return reply(s, be16(cdb + 7));
    }

    case 0xBE:   // READ CD
    case 0xB9: { // READ CD MSF
        if (!needMedium()) return fail(0x02, 0x3A, 0x00);
        const uint8_t type = (cdb[1] >> 2) & 0x07;
        if (type != 0 && type != 1) return fail(0x05, 0x64, 0x00);   // only CD-DA here
        uint32_t lba, count;
        if (op == 0xBE) {
            lba = be32(cdb + 2);
            count = be24(cdb + 6);
        } else {
            const uint32_t from = cdb[3] * 4500u + cdb[4] * 75u + cdb[5];
            const uint32_t to   = cdb[6] * 4500u + cdb[7] * 75u + cdb[8];
            if (from < 150 || to < from) return fail(0x05, 0x24, 0x00);
            lba = from - 150;
            count = to - from;
        }
        if (lba > kLeadOut || count > kLeadOut - lba) return fail(0x05, 0x21, 0x00);

        const uint8_t flags = cdb[9], sub = cdb[10] & 0x07;
        const uint32_t user = (flags & 0x10) ? kSectorBytes : 0;
        const uint32_t c2 = ((flags >> 1) & 0x03) == 1 ? 294 : ((flags >> 1) & 0x03) == 2 ? 296 : 0;
        const uint32_t subBytes = sub == 2 ? 16 : (sub == 1 || sub == 4) ? 96 : 0;
        if (sub != 0 && subBytes == 0) return fail(0x05, 0x24, 0x00);
        const uint32_t per = user + c2 + subBytes;

        uint64_t written = 0;
        for (uint32_t i = 0; i < count && per && data && written + per <= capacity; i++) {
            uint8_t * out = data + written;
            if (user) generateSector(lba + i, out);
            if (c2) memset(out + user, 0, c2);                 // no errors
            if (sub == 2) formattedQ(lba + i, out + user + c2);
            else if (subBytes) memset(out + user + c2, 0, subBytes);
            written += per;
        }
        r.length = (uint32_t)written;
        return r;
    }

    default:
        return fail(0x05, 0x20, 0x00);                         // invalid command operation code
    }
}

} // namespace magpie
