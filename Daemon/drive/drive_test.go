package drive

import (
	"bytes"
	"testing"
)

func TestSplitRead(t *testing.T) {
	// READ CD, LBA 1000, 400 sectors of 2352 bytes, limit 128 KB: 55 sectors a part.
	cdb := []byte{0xBE, 0x04, 0, 0, 0x03, 0xE8, 0, 0x01, 0x90, 0x10, 0, 0}
	parts := SplitRead(Request{CDB: cdb, AllocLen: 400 * 2352}, 128<<10)
	if len(parts) != 8 {
		t.Fatalf("got %d parts, want 8", len(parts))
	}
	total, next := 0, uint32(1000)
	for _, p := range parts {
		if p.AllocLen > 128<<10 {
			t.Errorf("part of %d bytes exceeds the limit", p.AllocLen)
		}
		lba := uint32(p.CDB[2])<<24 | uint32(p.CDB[3])<<16 | uint32(p.CDB[4])<<8 | uint32(p.CDB[5])
		n := int(p.CDB[6])<<16 | int(p.CDB[7])<<8 | int(p.CDB[8])
		if lba != next || n*2352 != p.AllocLen || p.CDB[1] != 0x04 || p.CDB[9] != 0x10 {
			t.Errorf("bad part: % x, %d bytes", p.CDB, p.AllocLen)
		}
		next += uint32(n)
		total += n
	}
	if total != 400 {
		t.Errorf("parts cover %d sectors, want 400", total)
	}
	if !bytes.Equal(cdb, []byte{0xBE, 0x04, 0, 0, 0x03, 0xE8, 0, 0x01, 0x90, 0x10, 0, 0}) {
		t.Error("the request's CDB was changed")
	}

	// READ(10), 100 sectors of 2048 bytes, limit 64 KB: 32 sectors a part.
	parts = SplitRead(Request{CDB: []byte{0x28, 0, 0, 0, 0, 16, 0, 0, 100, 0}, AllocLen: 100 * 2048}, 64<<10)
	if len(parts) != 4 || parts[3].CDB[5] != 16+96 || parts[3].CDB[8] != 4 {
		t.Errorf("READ(10) split wrong: %d parts", len(parts))
	}

	for name, req := range map[string]Request{
		"fits":         {CDB: cdb, AllocLen: 27 * 2352},
		"other opcode": {CDB: []byte{0x43, 0, 0, 0, 0, 0, 0, 0xFF, 0xFE, 0}, AllocLen: 65534},
		"odd buffer":   {CDB: cdb, AllocLen: 400*2352 + 1},
		"sector > max": {CDB: cdb, AllocLen: 400 * 2352},
	} {
		max := 128 << 10
		if name == "sector > max" {
			max = 1000
		}
		if SplitRead(req, max) != nil {
			t.Errorf("%s: expected no split", name)
		}
	}
}
