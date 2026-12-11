//go:build emulated

package emulated

/*
#cgo CXXFLAGS: -std=c++17
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
void * magpie_emulated_new(void);
void magpie_emulated_execute(void * drive, const uint8_t * cdb, uint8_t * data, size_t capacity,
                             uint8_t * status, uint32_t * length, uint8_t * sense, uint8_t * senseLength);
*/
import "C"

import (
	"unsafe"

	"magpie/drive"
)

type emulatedDrive struct{ handle unsafe.Pointer }

func init() {
	drive.Register("emulated", func(string) (drive.Drive, error) {
		return &emulatedDrive{handle: C.magpie_emulated_new()}, nil
	})
}

func (d *emulatedDrive) Description() string { return "Magpie emulated audio CD" }

func (d *emulatedDrive) Close() error {
	C.free(d.handle)
	return nil
}

func (d *emulatedDrive) Execute(req drive.Request) (drive.Response, error) {
	var cdb [16]byte
	copy(cdb[:], req.CDB)
	var data []byte
	var dataPtr *C.uint8_t
	if req.AllocLen > 0 {
		data = make([]byte, req.AllocLen)
		dataPtr = (*C.uint8_t)(unsafe.Pointer(&data[0]))
	}
	var status, senseLength C.uint8_t
	var length C.uint32_t
	var sense [18]byte
	C.magpie_emulated_execute(d.handle, (*C.uint8_t)(unsafe.Pointer(&cdb[0])), dataPtr, C.size_t(len(data)),
		&status, &length, (*C.uint8_t)(unsafe.Pointer(&sense[0])), &senseLength)
	return drive.Response{Status: uint8(status), Sense: sense[:senseLength], Data: data[:length]}, nil
}
