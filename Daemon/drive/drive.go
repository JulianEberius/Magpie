// Package drive runs SCSI commands against an optical drive. The interface is
// the same on every system; each system has its own way to reach the drive
// (SG_IO on Linux).
package drive

import (
	"errors"
	"fmt"
	"time"
)

// ErrTimeout means the drive did not answer in time.
var ErrTimeout = errors.New("drive timed out")

type Request struct {
	CDB      []byte
	DataOut  []byte // data for the drive, or nil
	AllocLen int    // most data to read from the drive, or 0
	Timeout  time.Duration
}

type Response struct {
	Status uint8 // SCSI status
	Sense  []byte
	Data   []byte
}

// A Drive executes one command at a time.
type Drive interface {
	Execute(Request) (Response, error) // an error means the command did not reach the drive
	Description() string
	Close() error
}

// Opener opens a drive by a system-specific path.
type Opener func(path string) (Drive, error)

var (
	platformOpen Opener                // set by the file for this system, if there is one
	named        = map[string]Opener{} // extra drives selected by name, such as "emulated"
)

// Register adds a drive that Open selects by name.
func Register(name string, open Opener) { named[name] = open }

// DefaultPath is the usual drive on this system, or "" if there is none.
var DefaultPath = ""

func Open(path string) (Drive, error) {
	if open, ok := named[path]; ok {
		return open(path)
	}
	if platformOpen == nil {
		return nil, fmt.Errorf("no optical drive support for this system in this build")
	}
	return platformOpen(path)
}

// IllegalRequest is the response for a command the daemon refuses: CHECK
// CONDITION with sense ILLEGAL REQUEST, INVALID COMMAND OPERATION CODE. The
// initiator handles it like a drive that lacks the command.
func IllegalRequest() Response {
	sense := make([]byte, 18)
	sense[0] = 0x70
	sense[2] = 0x05
	sense[7] = 10
	sense[12] = 0x20
	return Response{Status: 0x02, Sense: sense}
}

// Allowed reports whether the daemon passes a command on. Only commands that
// read from the disc or the drive, plus tray and speed control, are passed on:
// nothing that writes a disc, changes drive settings or updates firmware.
func Allowed(cdb []byte, hasDataOut bool) bool {
	if len(cdb) == 0 || hasDataOut {
		return false
	}
	switch cdb[0] {
	case 0x00, // TEST UNIT READY
		0x03, // REQUEST SENSE
		0x12, // INQUIRY
		0x1A, // MODE SENSE(6)
		0x1B, // START STOP UNIT (spin up or down, eject, load)
		0x1E, // PREVENT ALLOW MEDIUM REMOVAL
		0x25, // READ CAPACITY
		0x28, // READ(10)
		0x42, // READ SUB-CHANNEL
		0x43, // READ TOC/PMA/ATIP
		0x44, // READ HEADER
		0x46, // GET CONFIGURATION
		0x4A, // GET EVENT STATUS NOTIFICATION
		0x51, // READ DISC INFORMATION
		0x52, // READ TRACK INFORMATION
		0x5A, // MODE SENSE(10)
		0xA8, // READ(12)
		0xAC, // GET PERFORMANCE
		0xAD, // READ DISC STRUCTURE
		0xB9, // READ CD MSF
		0xBB, // SET CD SPEED
		0xBD, // MECHANISM STATUS
		0xBE: // READ CD
		return true
	}
	return false
}
