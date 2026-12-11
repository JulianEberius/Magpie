package server

import (
	"bytes"
	"net"
	"testing"
	"time"

	"magpie/drive"
	"magpie/protocol"
)

// fakeDrive answers INQUIRY and READ CD and records what reached it.
type fakeDrive struct{ seen [][]byte }

func (d *fakeDrive) Description() string { return "fake" }
func (d *fakeDrive) Close() error        { return nil }
func (d *fakeDrive) Execute(r drive.Request) (drive.Response, error) {
	d.seen = append(d.seen, r.CDB)
	switch r.CDB[0] {
	case 0x12:
		return drive.Response{Data: bytes.Repeat([]byte{0xAB}, 36)[:min(36, r.AllocLen)]}, nil
	case 0xBE:
		return drive.Response{Data: bytes.Repeat([]byte{0x5A}, r.AllocLen)}, nil
	case 0x00:
		return drive.Response{Status: 0x02, Sense: []byte{0x70, 0, 0x02, 0, 0, 0, 0, 10, 0, 0, 0, 0, 0x3A, 0}}, nil
	case 0x25:
		return drive.Response{}, drive.ErrTimeout
	}
	return drive.IllegalRequest(), nil
}

func start(t *testing.T) (*protocol.Client, *fakeDrive) {
	t.Helper()
	listener, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { listener.Close() })
	fake := &fakeDrive{}
	go (&Server{Drive: fake, Name: "test"}).Serve(listener)
	client, err := protocol.Dial(listener.Addr().String(), 2*time.Second)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { client.Close() })
	return client, fake
}

func TestCommands(t *testing.T) {
	client, fake := start(t)
	if client.Welcome.Name != "test" || client.Welcome.Drive != "fake" || client.Welcome.Version != protocol.Version {
		t.Fatalf("welcome: %+v", client.Welcome)
	}

	r, err := client.Execute(protocol.Command{Direction: protocol.DirIn, AllocLen: 36, CDB: []byte{0x12, 0, 0, 0, 36, 0}})
	if err != nil || r.Outcome != protocol.OutcomeCompleted || r.Status != 0 || len(r.Data) != 36 || r.Data[35] != 0xAB {
		t.Fatalf("INQUIRY: %+v %v", r, err)
	}

	const big = 400 * 2352
	r, err = client.Execute(protocol.Command{Direction: protocol.DirIn, AllocLen: big, CDB: []byte{0xBE, 4, 0, 0, 0, 0, 0, 1, 0x90, 0x10, 0, 0}})
	if err != nil || len(r.Data) != big || r.Data[big-1] != 0x5A {
		t.Fatalf("READ CD: %d bytes, %v", len(r.Data), err)
	}

	r, err = client.Execute(protocol.Command{CDB: []byte{0, 0, 0, 0, 0, 0}})
	if err != nil || r.Status != 0x02 || len(r.Sense) != 14 || r.Sense[12] != 0x3A {
		t.Fatalf("TEST UNIT READY: %+v %v", r, err)
	}

	r, err = client.Execute(protocol.Command{Direction: protocol.DirIn, AllocLen: 8, CDB: []byte{0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0}})
	if err != nil || r.Outcome != protocol.OutcomeTimeout {
		t.Fatalf("timeout: %+v %v", r, err)
	}
	if len(fake.seen) != 4 {
		t.Fatalf("%d commands reached the drive, expected 4", len(fake.seen))
	}
}

func TestRefusals(t *testing.T) {
	client, fake := start(t)
	refused := []protocol.Command{
		{CDB: []byte{0x2A, 0, 0, 0, 0, 0, 0, 0, 1, 0}, Direction: protocol.DirOut, DataOut: make([]byte, 2048)}, // WRITE(10)
		{CDB: []byte{0x3B, 0, 0, 0, 0, 0, 0, 0, 0, 0}},                                                          // WRITE BUFFER (firmware)
		{CDB: []byte{0x55, 0x10, 0, 0, 0, 0, 0, 0, 8, 0}, Direction: protocol.DirOut, DataOut: make([]byte, 8)}, // MODE SELECT(10)
		{CDB: []byte{0x04, 0, 0, 0, 0, 0}},                                                                      // FORMAT UNIT
		{CDB: []byte{0x12, 0, 0, 0, 36, 0}, Direction: protocol.DirOut, DataOut: []byte{1}},                     // allowed opcode with data-out
	}
	for _, cmd := range refused {
		r, err := client.Execute(cmd)
		if err != nil || r.Outcome != protocol.OutcomeCompleted || r.Status != 0x02 || len(r.Sense) < 13 || r.Sense[2] != 0x05 || r.Sense[12] != 0x20 {
			t.Fatalf("opcode 0x%02x: %+v %v", cmd.CDB[0], r, err)
		}
	}
	if len(fake.seen) != 0 {
		t.Fatalf("%d refused commands reached the drive", len(fake.seen))
	}
}

func TestWrongVersion(t *testing.T) {
	listener, _ := net.Listen("tcp", "127.0.0.1:0")
	defer listener.Close()
	go (&Server{Drive: &fakeDrive{}}).Serve(listener)
	conn, err := net.Dial("tcp", listener.Addr().String())
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	protocol.WriteFrame(conn, protocol.TypeHello, []byte("MGPI\x00\x63"))
	conn.SetReadDeadline(time.Now().Add(2 * time.Second))
	typ, _, err := protocol.ReadFrame(conn)
	if err != nil || typ != protocol.TypeError {
		t.Fatalf("type %d, %v", typ, err)
	}
}
