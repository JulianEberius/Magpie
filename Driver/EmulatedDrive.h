// EmulatedDrive: an MMC (CD-ROM) logical unit implemented in plain C++.
//
// It holds a fake audio CD: three tracks of pure tones (an A major chord,
// one note per track). Ripped audio can be checked bit for bit with
// generateSector().
//
// No DriverKit dependencies: the dext uses it, and so does the host-side test
// in Tests/, which runs the same code without loading a driver.

#ifndef Magpie_EmulatedDrive_h
#define Magpie_EmulatedDrive_h

#include <stddef.h>
#include <stdint.h>

namespace magpie {

struct ScsiResult {
    uint8_t  status = 0;         // SCSI status: 0x00 GOOD, 0x02 CHECK CONDITION
    uint32_t length = 0;         // bytes placed in the data-in buffer
    uint8_t  sense[18] = {};     // fixed-format sense data when status is CHECK CONDITION
    uint8_t  senseLength = 0;
};

class EmulatedDrive {
public:
    static constexpr uint32_t kTrackCount = 3;
    static constexpr uint32_t kSectorBytes = 2352;
    static constexpr uint32_t kSamplesPerSector = 588;   // stereo frames

    // Track i starts at kTrackStart[i]; the lead-out at kTrackStart[kTrackCount].
    // 10 s, 20 s and 30 s of audio (75 sectors per second); lead-out at 60 s.
    static constexpr uint32_t kTrackStart[kTrackCount + 1] = { 0, 750, 2250, 4500 };
    static constexpr uint32_t kTrackFrequency[kTrackCount] = { 440, 554, 659 };  // Hz: A, C#, E

    // EmulatedDrive is zero-initialised by its owner (IONewZero in the dext),
    // so it has no constructor: call reset() before use.
    void reset();

    // Executes one CDB. `data` is the data-in buffer (may be null) and
    // `capacity` its size in bytes. Data-out commands are not supported.
    ScsiResult execute(const uint8_t * cdb, uint8_t * data, size_t capacity);

    bool mediumPresent() const { return present; }

    // false: the disc is taken out and stays out (no re-insert after an
    // eject), until this is called with true. The dext uses the empty drive
    // while no bridge is attached.
    void setDiscAvailable(bool available);

    // The 2352 bytes of CD-DA audio at `lba` (16-bit little-endian, L/R).
    static void generateSector(uint32_t lba, uint8_t * out);

private:
    bool    present;
    bool    removalPrevented;
    bool    unitAttention;       // report "medium may have changed" once
    uint8_t pendingEvent;        // GET EVENT STATUS media event code, 0 if none
    uint8_t pollsSinceEject;     // the fake disc goes back in after a few polls
    bool    noDisc;              // setDiscAvailable(false): the tray stays empty
};

} // namespace magpie

#endif
