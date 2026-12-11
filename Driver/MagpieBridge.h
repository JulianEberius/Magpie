// The interface between the dext's user client and the bridge in the host
// app. HostApp/Bridge.swift mirrors these values by hand.
//
// The bridge opens the user client, registers an async callback with
// kMagpieBridgeRegister, and then gets one callback per SCSI command. It
// answers each with kMagpieBridgeComplete. While a bridge is registered the
// dext forwards every data-in and no-data command to it; without one the
// target is an empty drive.

#ifndef MagpieBridge_h
#define MagpieBridge_h

#include <stdint.h>

enum {
    kMagpieBridgeRegister = 0,   // async, no arguments
    kMagpieBridgeComplete = 1,   // structure input: MagpieBridgeCompletion, then the data
};

// Scalars of the async callback for one command.
enum {
    kMagpieCommandTag = 0,       // echo in the completion
    kMagpieCommandCDBLow,        // CDB bytes 0...7, byte 0 in the lowest 8 bits
    kMagpieCommandCDBHigh,       // CDB bytes 8...15
    kMagpieCommandCDBLength,
    kMagpieCommandDataLength,    // data-in bytes wanted, 0 for none
    kMagpieCommandTimeoutMs,
    kMagpieCommandScalarCount
};

enum {
    kMagpieOutcomeCompleted = 0, // status and sense are the drive's
    kMagpieOutcomeFailed    = 1, // the command did not reach the drive
};

struct MagpieBridgeCompletion {
    uint32_t tag;
    uint8_t  outcome;
    uint8_t  status;             // SCSI status
    uint8_t  senseLength;        // at most 32
    uint8_t  reserved;
    uint8_t  sense[32];
    uint32_t dataLength;         // bytes of data following this header
    uint32_t reserved2;
};                               // 48 bytes

#endif
