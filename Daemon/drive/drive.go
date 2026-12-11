// Package drive runs SCSI commands against an optical drive. The interface is
// the same on every system; each system has its own way to reach the drive
// (SG_IO on Linux).
package drive

import (
	"encoding/binary"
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

// SplitRead breaks a READ CD or READ(10) that asks for more than max bytes
// into several commands for consecutive sectors, each within max. It returns
// nil when the request needs no split or cannot be split. A system may limit
// the size of one transfer (Linux: the queue's max_hw_sectors_kb, 128 KB for
// a PATA drive) while a client asks for more in one command (macOS: up to
// 1 MB).
func SplitRead(req Request, max int) []Request {
	if req.AllocLen <= max || len(req.DataOut) > 0 || len(req.CDB) < 10 {
		return nil
	}
	var sectors int
	switch req.CDB[0] {
	case 0xBE: // READ CD: LBA in bytes 2-5, sector count in bytes 6-8
		if len(req.CDB) < 12 {
			return nil
		}
		sectors = int(req.CDB[6])<<16 | int(req.CDB[7])<<8 | int(req.CDB[8])
	case 0x28: // READ(10): LBA in bytes 2-5, sector count in bytes 7-8
		sectors = int(binary.BigEndian.Uint16(req.CDB[7:9]))
	default:
		return nil
	}
	if sectors < 2 || req.AllocLen%sectors != 0 {
		return nil
	}
	size := req.AllocLen / sectors // bytes per sector as the client sized its buffer
	per := max / size
	if per < 1 {
		return nil
	}
	lba := binary.BigEndian.Uint32(req.CDB[2:6])
	var parts []Request
	for done := 0; done < sectors; done += per {
		n := per
		if n > sectors-done {
			n = sectors - done
		}
		cdb := append([]byte(nil), req.CDB...)
		binary.BigEndian.PutUint32(cdb[2:6], lba+uint32(done))
		if cdb[0] == 0xBE {
			cdb[6], cdb[7], cdb[8] = byte(n>>16), byte(n>>8), byte(n)
		} else {
			binary.BigEndian.PutUint16(cdb[7:9], uint16(n))
		}
		parts = append(parts, Request{CDB: cdb, AllocLen: n * size, Timeout: req.Timeout})
	}
	return parts
}
