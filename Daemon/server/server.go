// Package server serves a drive to Magpie clients over TCP.
package server

import (
	"errors"
	"fmt"
	"log"
	"net"
	"sync"
	"time"

	"magpie/drive"
	"magpie/protocol"
)

const (
	defaultTimeout = 30 * time.Second
	maxTimeout     = 5 * time.Minute
	helloTimeout   = 10 * time.Second
)

type Server struct {
	Drive   drive.Drive
	Name    string
	Verbose bool // log every command; successful reads only as a count

	reads     int // successful reads since the last verbose line
	readBytes int

	mu      sync.Mutex     // the drive runs one command at a time, across all clients
	refused map[uint8]bool // opcodes already logged as refused
	failing string         // the drive error logged last; "" while the drive answers
}

func (s *Server) Serve(listener net.Listener) error {
	for {
		conn, err := listener.Accept()
		if err != nil {
			return err
		}
		go s.handle(conn)
	}
}

func (s *Server) handle(conn net.Conn) {
	defer conn.Close()
	peer := conn.RemoteAddr()
	fail := func(text string) {
		protocol.WriteFrame(conn, protocol.TypeError, []byte(text))
		log.Printf("%v: %s", peer, text)
	}

	conn.SetReadDeadline(time.Now().Add(helloTimeout))
	typ, payload, err := protocol.ReadFrame(conn)
	if err != nil {
		return
	}
	version, err := protocol.DecodeHello(payload)
	if typ != protocol.TypeHello || err != nil {
		fail("expected a Magpie hello")
		return
	}
	if version != protocol.Version {
		fail(fmt.Sprintf("protocol version %d is not supported, this daemon speaks %d", version, protocol.Version))
		return
	}
	conn.SetReadDeadline(time.Time{})
	welcome := protocol.Welcome{Version: protocol.Version, Name: s.Name, Drive: s.Drive.Description()}
	if protocol.WriteFrame(conn, protocol.TypeWelcome, welcome.Encode()) != nil {
		return
	}
	log.Printf("%v: connected", peer)
	defer log.Printf("%v: disconnected", peer)

	for {
		typ, payload, err := protocol.ReadFrame(conn)
		if err != nil {
			return
		}
		if typ != protocol.TypeCommand {
			fail(fmt.Sprintf("unexpected message type %d", typ))
			return
		}
		cmd, err := protocol.DecodeCommand(payload)
		if err != nil {
			fail(err.Error())
			return
		}
		result := s.execute(cmd)
		if protocol.WriteFrame(conn, protocol.TypeResult, result.Encode()) != nil {
			return
		}
	}
}

func (s *Server) execute(cmd protocol.Command) protocol.Result {
	result := protocol.Result{Tag: cmd.Tag}
	s.mu.Lock()
	defer s.mu.Unlock()

	if !drive.Allowed(cmd.CDB, cmd.Direction == protocol.DirOut || len(cmd.DataOut) > 0) {
		if s.refused == nil {
			s.refused = map[uint8]bool{}
		}
		if !s.refused[cmd.CDB[0]] {
			s.refused[cmd.CDB[0]] = true
			log.Printf("refusing opcode 0x%02x (logged once)", cmd.CDB[0])
		}
		refusal := drive.IllegalRequest()
		result.Status, result.Sense = refusal.Status, refusal.Sense
		return result
	}

	timeout := time.Duration(cmd.TimeoutMs) * time.Millisecond
	if timeout <= 0 {
		timeout = defaultTimeout
	} else if timeout > maxTimeout {
		timeout = maxTimeout
	}
	request := drive.Request{CDB: cmd.CDB, Timeout: timeout}
	if cmd.Direction == protocol.DirIn {
		request.AllocLen = int(cmd.AllocLen)
	}
	started := time.Now()
	response, err := s.Drive.Execute(request)
	if s.Verbose {
		s.trace(cmd, response, err, time.Since(started))
	}
	switch {
	case errors.Is(err, drive.ErrTimeout):
		result.Outcome = protocol.OutcomeTimeout
	case err != nil:
		// A client polls about once a second: log a failure once, not each time.
		if text := err.Error(); text != s.failing {
			s.failing = text
			log.Printf("the drive does not take commands: %v (opcode 0x%02x; logged once until it changes)", err, cmd.CDB[0])
		}
		result.Outcome = protocol.OutcomeFailed
	default:
		if s.failing != "" {
			s.failing = ""
			log.Printf("the drive takes commands again")
		}
		result.Status, result.Sense, result.Data = response.Status, response.Sense, response.Data
		if len(result.Data) > int(cmd.AllocLen) {
			result.Data = result.Data[:cmd.AllocLen]
		}
	}
	return result
}

// trace logs one command for -verbose. Successful READ CD and READ(10) would
// drown everything else, so they are counted and reported with the next line.
func (s *Server) trace(cmd protocol.Command, response drive.Response, err error, took time.Duration) {
	op := cmd.CDB[0]
	if err == nil && response.Status == 0 && (op == 0xBE || op == 0x28) {
		s.reads++
		s.readBytes += len(response.Data)
		if s.reads < 500 {
			return
		}
	}
	if s.reads > 0 {
		log.Printf("verbose: %d reads ok, %d bytes", s.reads, s.readBytes)
		s.reads, s.readBytes = 0, 0
		if err == nil && response.Status == 0 && (op == 0xBE || op == 0x28) {
			return
		}
	}
	switch {
	case err != nil:
		log.Printf("verbose: % x (want %d) -> %v, %v", cmd.CDB, cmd.AllocLen, err, took.Round(time.Millisecond))
	case response.Status != 0:
		log.Printf("verbose: % x (want %d) -> status 0x%02x sense % x, %v", cmd.CDB, cmd.AllocLen, response.Status, response.Sense, took.Round(time.Millisecond))
	default:
		head := response.Data
		if len(head) > 16 {
			head = head[:16]
		}
		log.Printf("verbose: % x (want %d) -> ok, %d bytes [% x], %v", cmd.CDB, cmd.AllocLen, len(response.Data), head, took.Round(time.Millisecond))
	}
}
