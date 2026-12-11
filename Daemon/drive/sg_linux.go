//go:build linux

package drive

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"runtime"
	"sort"
	"strings"
	"sync"
	"syscall"
	"time"
	"unsafe"
)

// Linux: the SCSI generic ioctl SG_IO on the block device (/dev/sr0).

const (
	sgIOctl        = 0x2285
	sgDxferNone    = -1
	sgDxferToDev   = -2
	sgDxferFromDev = -3
	didNoConnect   = 0x01
	didTimeOut     = 0x03
	didBadTarget   = 0x04

	// AutoPath selects the first optical drive that opens.
	AutoPath = "auto"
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

// sgDrive opens its device when needed and again after losing it. The kernel
// can drop and re-detect a drive (a laptop bay, a flaky cable); it then comes
// back under a new name, such as /dev/sr1 for /dev/sr0, and the old handle
// answers "no such device" forever.
type sgDrive struct {
	path string // a device node, or AutoPath

	mu      sync.Mutex
	file    *os.File // nil while no drive is open
	desc    string
	maxData int // most bytes the kernel takes in one SG_IO for this device
	lastTry time.Time
}

func init() {
	platformOpen = openSG
	DefaultPath = AutoPath
}

func openSG(path string) (Drive, error) {
	d := &sgDrive{path: path}
	d.mu.Lock()
	defer d.mu.Unlock()
	// A named device must be there at start, to catch a mistyped path. With
	// AutoPath the daemon also starts without a drive and waits for one.
	if err := d.open(); err != nil && path != AutoPath {
		return nil, err
	}
	return d, nil
}

// candidates lists the device nodes to try, in order.
func (d *sgDrive) candidates() []string {
	if d.path != AutoPath {
		return []string{d.path}
	}
	nodes, _ := filepath.Glob("/dev/sr[0-9]*")
	sort.Strings(nodes)
	return nodes
}

// open opens the first candidate that works. Call with mu held.
func (d *sgDrive) open() error {
	d.lastTry = time.Now()
	err := errors.New("no optical drive found (/dev/sr*)")
	for _, node := range d.candidates() {
		// O_NONBLOCK lets the open succeed without a disc. Tray and speed
		// commands need write access to the device node; reading does not.
		file, e := os.OpenFile(node, os.O_RDWR|syscall.O_NONBLOCK, 0)
		if e != nil {
			file, e = os.OpenFile(node, os.O_RDONLY|syscall.O_NONBLOCK, 0)
		}
		if e != nil {
			err = e
			continue
		}
		desc := node
		inquiry := []byte{0x12, 0, 0, 0, 36, 0}
		r, e := sgIO(file, Request{CDB: inquiry, AllocLen: 36, Timeout: 10 * time.Second})
		if e != nil {
			file.Close()
			err = fmt.Errorf("%s: %w", node, e)
			continue
		}
		if r.Status == 0 && len(r.Data) >= 36 {
			desc = strings.Join(strings.Fields(string(r.Data[8:16])+" "+string(r.Data[16:32])), " ") + " (" + node + ")"
		}
		d.file, d.desc, d.maxData = file, desc, maxTransfer(node)
		return nil
	}
	return err
}

func (d *sgDrive) Description() string {
	d.mu.Lock()
	defer d.mu.Unlock()
	if d.file == nil {
		if time.Since(d.lastTry) > time.Second {
			d.open()
		}
		if d.file == nil {
			return "no drive"
		}
	}
	return d.desc
}

func (d *sgDrive) Close() error {
	d.mu.Lock()
	defer d.mu.Unlock()
	if d.file == nil {
		return nil
	}
	err := d.file.Close()
	d.file = nil
	return err
}

// errGone means the device behind the handle is no longer there.
var errGone = errors.New("the drive is gone")

func (d *sgDrive) Execute(req Request) (Response, error) {
	d.mu.Lock()
	defer d.mu.Unlock()
	if d.file == nil {
		// A client polls about once a second; do not scan more often.
		if time.Since(d.lastTry) < time.Second {
			return Response{}, errors.New("no optical drive open")
		}
		if err := d.open(); err != nil {
			return Response{}, err
		}
	}
	resp, err := d.run(req)
	if errors.Is(err, errGone) {
		d.file.Close()
		d.file = nil // look for the drive again on the next command
	}
	return resp, err
}

// run executes a request, as several commands when it is a read too large
// for one SG_IO: the kernel answers those with EIO.
func (d *sgDrive) run(req Request) (Response, error) {
	parts := SplitRead(req, d.maxData)
	if parts == nil {
		return sgIO(d.file, req)
	}
	var whole Response
	for _, part := range parts {
		resp, err := sgIO(d.file, part)
		if err != nil {
			return Response{}, err
		}
		if resp.Status != 0 || len(resp.Data) != part.AllocLen {
			// The drive's own answer for the part that failed or came up
			// short, without the data before it.
			resp.Data = nil
			return resp, nil
		}
		whole.Data = append(whole.Data, resp.Data...)
	}
	return whole, nil
}

// maxTransfer reads the block queue's limit for one request, which SG_IO
// enforces on the data length.
func maxTransfer(node string) int {
	const fallback = 64 << 10
	real, err := filepath.EvalSymlinks(node)
	if err != nil {
		return fallback
	}
	text, err := os.ReadFile("/sys/block/" + filepath.Base(real) + "/queue/max_hw_sectors_kb")
	if err != nil {
		return fallback
	}
	var kb int
	if _, err := fmt.Sscan(strings.TrimSpace(string(text)), &kb); err != nil || kb < 4 {
		return fallback
	}
	return kb << 10
}

// sgIO runs one command with the SG_IO ioctl.
func sgIO(file *os.File, req Request) (Response, error) {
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
	_, _, errno := syscall.Syscall(syscall.SYS_IOCTL, file.Fd(), sgIOctl, uintptr(unsafe.Pointer(&hdr)))
	runtime.KeepAlive(cdb)
	runtime.KeepAlive(sense)
	runtime.KeepAlive(data)
	if errno == syscall.ENODEV || errno == syscall.ENXIO || errno == syscall.EBADF {
		return Response{}, fmt.Errorf("%w: SG_IO: %v", errGone, errno)
	}
	if errno != 0 {
		return Response{}, fmt.Errorf("SG_IO: %w", errno)
	}
	switch hdr.hostStatus {
	case 0:
	case didTimeOut:
		return Response{}, ErrTimeout
	case didNoConnect, didBadTarget:
		// The kernel has no device behind this handle any more.
		return Response{}, fmt.Errorf("%w: SG_IO: host status 0x%02x", errGone, hdr.hostStatus)
	default:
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
