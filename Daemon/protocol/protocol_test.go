package protocol

import (
	"bytes"
	"testing"
)

func TestRoundTrip(t *testing.T) {
	cmd := Command{Tag: 7, Direction: DirIn, TimeoutMs: 1500, AllocLen: 2352, CDB: []byte{0xBE, 4, 0, 0, 0, 0, 0, 0, 1, 0x10, 0, 0}}
	var wire bytes.Buffer
	if err := WriteFrame(&wire, TypeCommand, cmd.Encode()); err != nil {
		t.Fatal(err)
	}
	typ, payload, err := ReadFrame(&wire)
	got, err2 := DecodeCommand(payload)
	if err != nil || err2 != nil || typ != TypeCommand || got.Tag != 7 || got.Direction != DirIn || got.TimeoutMs != 1500 ||
		got.AllocLen != 2352 || !bytes.Equal(got.CDB, cmd.CDB) || len(got.DataOut) != 0 {
		t.Fatalf("%+v %v %v", got, err, err2)
	}

	res := Result{Tag: 7, Status: 2, Sense: []byte{0x70, 0, 5}, Data: []byte{1, 2, 3}}
	back, err := DecodeResult(res.Encode())
	if err != nil || back.Tag != 7 || back.Status != 2 || !bytes.Equal(back.Sense, res.Sense) || !bytes.Equal(back.Data, res.Data) {
		t.Fatalf("%+v %v", back, err)
	}

	w, err := DecodeWelcome(Welcome{Version: Version, Name: "box", Drive: "ACME CD (/dev/sr0)"}.Encode())
	if err != nil || w.Version != Version || w.Name != "box" || w.Drive != "ACME CD (/dev/sr0)" {
		t.Fatalf("%+v %v", w, err)
	}
	if v, err := DecodeHello(EncodeHello()); err != nil || v != Version {
		t.Fatalf("%d %v", v, err)
	}
}

func TestMalformed(t *testing.T) {
	good := Command{CDB: make([]byte, 10)}.Encode()
	for n := 0; n < len(good); n++ {
		if _, err := DecodeCommand(good[:n]); err == nil {
			t.Fatalf("command truncated to %d bytes accepted", n)
		}
	}
	if _, err := DecodeCommand(Command{CDB: make([]byte, 3)}.Encode()); err == nil {
		t.Fatal("3-byte CDB accepted")
	}
	if _, err := DecodeCommand(Command{CDB: make([]byte, 6), AllocLen: MaxData + 1}.Encode()); err == nil {
		t.Fatal("oversized AllocLen accepted")
	}
	if _, _, err := ReadFrame(bytes.NewReader([]byte{0xFF, 0xFF, 0xFF, 0xFF, 1})); err == nil {
		t.Fatal("oversized frame accepted")
	}
	if _, err := DecodeResult([]byte{0, 0, 0, 1, 0, 2, 9, 1}); err == nil {
		t.Fatal("result with short sense accepted")
	}
}
