// Package discovery announces and finds Magpie daemons on the local network
// with multicast DNS service discovery (Bonjour, Avahi), IPv4 only.
package discovery

import (
	"encoding/binary"
	"errors"
	"strings"
)

const (
	typeA   = 1
	typePTR = 12
	typeTXT = 16
	typeSRV = 33
	typeANY = 255

	classIN    = 1
	cacheFlush = 0x8000
)

type question struct {
	name  string // lower case, no trailing dot
	qtype uint16
}

type record struct {
	name  string
	rtype uint16
	class uint16
	ttl   uint32
	data  []byte // raw RDATA
	// decoded when parsing:
	target string // PTR, SRV
	port   uint16 // SRV
}

type message struct {
	response  bool
	questions []question
	records   []record // answers and additionals
}

var errMalformed = errors.New("malformed DNS message")

func appendName(b []byte, name string) []byte {
	for _, label := range strings.Split(strings.TrimSuffix(name, "."), ".") {
		if label == "" {
			continue
		}
		if len(label) > 63 {
			label = label[:63]
		}
		b = append(b, byte(len(label)))
		b = append(b, label...)
	}
	return append(b, 0)
}

func readName(msg []byte, off int) (name string, next int, err error) {
	var labels []string
	next = -1
	for hops := 0; hops < 32; hops++ {
		if off >= len(msg) {
			return "", 0, errMalformed
		}
		n := int(msg[off])
		switch {
		case n == 0:
			if next < 0 {
				next = off + 1
			}
			return strings.Join(labels, "."), next, nil
		case n&0xC0 == 0xC0: // compression pointer
			if off+1 >= len(msg) {
				return "", 0, errMalformed
			}
			if next < 0 {
				next = off + 2
			}
			off = int(binary.BigEndian.Uint16(msg[off:]) & 0x3FFF)
		case n > 63 || off+1+n > len(msg):
			return "", 0, errMalformed
		default:
			labels = append(labels, string(msg[off+1:off+1+n]))
			off += 1 + n
		}
	}
	return "", 0, errMalformed
}

func parse(msg []byte) (m message, err error) {
	if len(msg) < 12 {
		return m, errMalformed
	}
	m.response = msg[2]&0x80 != 0
	qd := int(binary.BigEndian.Uint16(msg[4:]))
	rr := int(binary.BigEndian.Uint16(msg[6:])) + int(binary.BigEndian.Uint16(msg[8:])) + int(binary.BigEndian.Uint16(msg[10:]))
	off := 12
	for i := 0; i < qd; i++ {
		var name string
		if name, off, err = readName(msg, off); err != nil || off+4 > len(msg) {
			return m, errMalformed
		}
		m.questions = append(m.questions, question{strings.ToLower(name), binary.BigEndian.Uint16(msg[off:])})
		off += 4
	}
	for i := 0; i < rr; i++ {
		var r record
		if r.name, off, err = readName(msg, off); err != nil || off+10 > len(msg) {
			return m, errMalformed
		}
		r.rtype = binary.BigEndian.Uint16(msg[off:])
		r.class = binary.BigEndian.Uint16(msg[off+2:])
		r.ttl = binary.BigEndian.Uint32(msg[off+4:])
		n := int(binary.BigEndian.Uint16(msg[off+8:]))
		off += 10
		if off+n > len(msg) {
			return m, errMalformed
		}
		r.data = msg[off : off+n]
		switch r.rtype {
		case typePTR:
			r.target, _, err = readName(msg, off)
		case typeSRV:
			if n < 7 {
				return m, errMalformed
			}
			r.port = binary.BigEndian.Uint16(msg[off+4:])
			r.target, _, err = readName(msg, off+6)
		}
		if err != nil {
			return m, errMalformed
		}
		off += n
		m.records = append(m.records, r)
	}
	return m, nil
}

func appendRecord(b []byte, r record) []byte {
	b = appendName(b, r.name)
	b = binary.BigEndian.AppendUint16(b, r.rtype)
	b = binary.BigEndian.AppendUint16(b, r.class)
	b = binary.BigEndian.AppendUint32(b, r.ttl)
	b = binary.BigEndian.AppendUint16(b, uint16(len(r.data)))
	return append(b, r.data...)
}

func buildResponse(answers []record) []byte {
	b := []byte{0, 0, 0x84, 0, 0, 0, 0, 0, 0, 0, 0, 0} // response, authoritative
	binary.BigEndian.PutUint16(b[6:], uint16(len(answers)))
	for _, r := range answers {
		b = appendRecord(b, r)
	}
	return b
}

func buildQuery(name string, qtype uint16) []byte {
	b := []byte{0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0}
	b = appendName(b, name)
	b = binary.BigEndian.AppendUint16(b, qtype)
	return binary.BigEndian.AppendUint16(b, classIN)
}
