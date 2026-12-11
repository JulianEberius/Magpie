//go:build emulated

// C interface to EmulatedDrive for cgo. The emulation itself is compiled from
// the driver's source, so the daemon and the dext share one fake disc.
#include "../../../Driver/EmulatedDrive.cpp"

#include <stdlib.h>
#include <string.h>

extern "C" void * magpie_emulated_new(void)
{
    void * memory = calloc(1, sizeof(magpie::EmulatedDrive));   // zero-initialised, as in the dext
    static_cast<magpie::EmulatedDrive *>(memory)->reset();
    return memory;
}

extern "C" void magpie_emulated_execute(void * drive, const uint8_t * cdb, uint8_t * data, size_t capacity,
                                        uint8_t * status, uint32_t * length, uint8_t * sense, uint8_t * senseLength)
{
    magpie::ScsiResult result = static_cast<magpie::EmulatedDrive *>(drive)->execute(cdb, data, capacity);
    *status = result.status;
    *length = result.length;
    *senseLength = result.senseLength;
    memcpy(sense, result.sense, result.senseLength);
}
