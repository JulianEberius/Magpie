// Package protocol is the Magpie wire protocol: one SCSI command per request,
// over TCP. See ../PROTOCOL.md.
package protocol

import (
	"encoding/binary"
	"errors"
	"fmt"
	"io"
)

const (
	Version     = 1
	Magic       = "MGPI"
	DefaultPort = 9180
	ServiceType = "_magpie._tcp"

	// MaxData bounds the data of one command in either direction.
	MaxData  = 4 << 20
	maxFrame = MaxData + 1024
)

// Message types.
const (
	TypeHello   = 1 // client → server
	TypeWelcome = 2 // server → client
	TypeCommand = 3 // client → server
	TypeResult  = 4 // server → client
	TypeError   = 5 // server → client, then the server closes the connection
)

// Data direction of a command.
const (
	DirNone = 0
	DirIn   = 1 // drive → client
	DirOut  = 2 // client → drive
)

// Outcome says whether the command reached the drive.
const (
	OutcomeCompleted = 0 // Status and Sense are the drive's (or the daemon's refusal)
	OutcomeFailed    = 1 // the daemon could not deliver the command to the drive
	OutcomeTimeout   = 2 // the drive did not answer in time
)

type Welcome struct {
	Version uint16
	Name    string // name of the daemon's machine
	Drive   string // description of the drive, for display
}

type Command struct {
	Tag       uint32 // echoed in the result
	Direction uint8
	TimeoutMs uint32 // 0: the daemon's default
	AllocLen  uint32 // DirIn: the most data the client accepts
	CDB       []byte // 6 to 16 bytes
	DataOut   []byte // DirOut only
}

type Result struct {
	Tag     uint32
	Outcome uint8
	Status  uint8 // SCSI status: 0x00 GOOD, 0x02 CHECK CONDITION, ...
	Sense   []byte
	Data    []byte // DirIn: the bytes the drive returned
}

// WriteFrame sends one message: a 4-byte big-endian length of what follows,
// the type byte, then the payload.
func WriteFrame(w io.Writer, typ uint8, payload []byte) error {
	buf := make([]byte, 5+len(payload))
	binary.BigEndian.PutUint32(buf, uint32(1+len(payload)))
	buf[4] = typ
	copy(buf[5:], payload)
	_, err := w.Write(buf)
	return err
}

func ReadFrame(r io.Reader) (typ uint8, payload []byte, err error) {
	var head [5]byte
	if _, err = io.ReadFull(r, head[:]); err != nil {
		return 0, nil, err
	}
	n := binary.BigEndian.Uint32(head[:4])
	if n < 1 || n > maxFrame {
		return 0, nil, fmt.Errorf("frame length %d out of range", n)
	}
	payload = make([]byte, n-1)
	if _, err = io.ReadFull(r, payload); err != nil {
		return 0, nil, err
	}
	return head[4], payload, nil
}

func EncodeHello() []byte {
	return append([]byte(Magic), byte(Version>>8), byte(Version&0xFF))
}

func DecodeHello(p []byte) (version uint16, err error) {
	if len(p) < 6 || string(p[:4]) != Magic {
		return 0, errors.New("not a Magpie hello")
	}
	return binary.BigEndian.Uint16(p[4:]), nil
}

func short(s string) string {
	if len(s) > 255 {
		return s[:255]
	}
	return s
}

func (w Welcome) Encode() []byte {
	name, drive := short(w.Name), short(w.Drive)
	p := []byte{byte(w.Version >> 8), byte(w.Version), byte(len(name))}
	p = append(p, name...)
	p = append(p, byte(len(drive)))
	return append(p, drive...)
}

func DecodeWelcome(p []byte) (w Welcome, err error) {
	bad := errors.New("malformed welcome")
	if len(p) < 3 {
		return w, bad
	}
	w.Version = binary.BigEndian.Uint16(p)
	n := int(p[2])
	if len(p) < 3+n+1 {
		return w, bad
	}
	w.Name = string(p[3 : 3+n])
	m := int(p[3+n])
	if len(p) < 3+n+1+m {
		return w, bad
	}
	w.Drive = string(p[4+n : 4+n+m])
	return w, nil
}

func (c Command) Encode() []byte {
	p := make([]byte, 14, 14+len(c.CDB)+len(c.DataOut))
	binary.BigEndian.PutUint32(p[0:], c.Tag)
	p[4] = c.Direction
	binary.BigEndian.PutUint32(p[5:], c.TimeoutMs)
	binary.BigEndian.PutUint32(p[9:], c.AllocLen)
	p[13] = byte(len(c.CDB))
	p = append(p, c.CDB...)
	return append(p, c.DataOut...)
}

func DecodeCommand(p []byte) (c Command, err error) {
	if len(p) < 14 {
		return c, errors.New("malformed command")
	}
	c.Tag = binary.BigEndian.Uint32(p[0:])
	c.Direction = p[4]
	c.TimeoutMs = binary.BigEndian.Uint32(p[5:])
	c.AllocLen = binary.BigEndian.Uint32(p[9:])
	n := int(p[13])
	if n < 6 || n > 16 || len(p) < 14+n {
		return c, errors.New("malformed command: CDB length")
	}
	c.CDB = p[14 : 14+n]
	c.DataOut = p[14+n:]
	if c.Direction > DirOut {
		return c, errors.New("malformed command: direction")
	}
	if c.AllocLen > MaxData || len(c.DataOut) > MaxData {
		return c, errors.New("command data too large")
	}
	return c, nil
}

func (r Result) Encode() []byte {
	sense := r.Sense
	if len(sense) > 255 {
		sense = sense[:255]
	}
	p := make([]byte, 7, 7+len(sense)+len(r.Data))
	binary.BigEndian.PutUint32(p[0:], r.Tag)
	p[4] = r.Outcome
	p[5] = r.Status
	p[6] = byte(len(sense))
	p = append(p, sense...)
	return append(p, r.Data...)
}

func DecodeResult(p []byte) (r Result, err error) {
	if len(p) < 7 || len(p) < 7+int(p[6]) {
		return r, errors.New("malformed result")
	}
	r.Tag = binary.BigEndian.Uint32(p[0:])
	r.Outcome = p[4]
	r.Status = p[5]
	n := int(p[6])
	r.Sense = p[7 : 7+n]
	r.Data = p[7+n:]
	return r, nil
}
