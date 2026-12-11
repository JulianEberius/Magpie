//go:build linux

package drive

import (
	"fmt"
	"os"
	"runtime"
	"strings"
	"syscall"
	"unsafe"
)

// Linux: the SCSI generic ioctl SG_IO on the block device (/dev/sr0).

const (
	sgIO           = 0x2285
	sgDxferNone    = -1
	sgDxferToDev   = -2
	sgDxferFromDev = -3
	didTimeOut     = 0x03
)

// struct sg_io_hdr from <scsi/sg.h>.
type sgIOHdr struct {
	interfaceID    int32
	dxferDirection int32
	cmdLen         uint8
	mxSbLen        uint8
	iovecCount     uint16
	dxferLen       uint32
	dxferp         unsafe.Pointer
	cmdp           unsafe.Pointer
	sbp            unsafe.Pointer
	timeout        uint32 // milliseconds
	flags          uint32
	packID         int32
	usrPtr         unsafe.Pointer
	status         uint8
	maskedStatus   uint8
	msgStatus      uint8
	sbLenWr        uint8
	hostStatus     uint16
	driverStatus   uint16
	resid          int32
	duration       uint32
	info           uint32
}

type sgDrive struct {
	file *os.File
	desc string
}

func init() {
	platformOpen = openSG
	DefaultPath = "/dev/sr0"
}

func openSG(path string) (Drive, error) {
	// O_NONBLOCK lets the open succeed without a disc. Tray and speed commands
	// need write access to the device node; reading does not.
	file, err := os.OpenFile(path, os.O_RDWR|syscall.O_NONBLOCK, 0)
	if err != nil {
		file, err = os.OpenFile(path, os.O_RDONLY|syscall.O_NONBLOCK, 0)
	}
	if err != nil {
		return nil, err
	}
	d := &sgDrive{file: file, desc: path}
	inquiry := []byte{0x12, 0, 0, 0, 36, 0}
	if r, err := d.Execute(Request{CDB: inquiry, AllocLen: 36}); err == nil && r.Status == 0 && len(r.Data) >= 36 {
		d.desc = strings.Join(strings.Fields(string(r.Data[8:16])+" "+string(r.Data[16:32])), " ") + " (" + path + ")"
	}
	return d, nil
}

func (d *sgDrive) Description() string { return d.desc }
func (d *sgDrive) Close() error        { return d.file.Close() }

func (d *sgDrive) Execute(req Request) (Response, error) {
	sense := make([]byte, 64)
	cdb := append([]byte(nil), req.CDB...)
	hdr := sgIOHdr{
		interfaceID:    'S',
		dxferDirection: sgDxferNone,
		cmdLen:         uint8(len(cdb)),
		mxSbLen:        uint8(len(sense)),
		cmdp:           unsafe.Pointer(&cdb[0]),
		sbp:            unsafe.Pointer(&sense[0]),
		timeout:        uint32(req.Timeout.Milliseconds()),
	}
	var data []byte
	switch {
	case len(req.DataOut) > 0:
		data = req.DataOut
		hdr.dxferDirection = sgDxferToDev
	case req.AllocLen > 0:
		data = make([]byte, req.AllocLen)
		hdr.dxferDirection = sgDxferFromDev
	}
	if len(data) > 0 {
		hdr.dxferLen = uint32(len(data))
		hdr.dxferp = unsafe.Pointer(&data[0])
	}
	_, _, errno := syscall.Syscall(syscall.SYS_IOCTL, d.file.Fd(), sgIO, uintptr(unsafe.Pointer(&hdr)))
	runtime.KeepAlive(cdb)
	runtime.KeepAlive(sense)
	runtime.KeepAlive(data)
	if errno != 0 {
		return Response{}, fmt.Errorf("SG_IO: %w", errno)
	}
	if hdr.hostStatus == didTimeOut {
		return Response{}, ErrTimeout
	}
	if hdr.hostStatus != 0 {
		return Response{}, fmt.Errorf("SG_IO: host status 0x%02x", hdr.hostStatus)
	}
	resp := Response{Status: hdr.status, Sense: sense[:hdr.sbLenWr]}
	if hdr.dxferDirection == sgDxferFromDev {
		n := len(data) - int(hdr.resid)
		if n < 0 || n > len(data) {
			n = len(data)
		}
		resp.Data = data[:n]
	}
	return resp, nil
}
