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
	Drive drive.Drive
	Name  string

	mu      sync.Mutex     // the drive runs one command at a time, across all clients
	refused map[uint8]bool // opcodes already logged as refused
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
	response, err := s.Drive.Execute(request)
	switch {
	case errors.Is(err, drive.ErrTimeout):
		result.Outcome = protocol.OutcomeTimeout
	case err != nil:
		log.Printf("opcode 0x%02x: %v", cmd.CDB[0], err)
		result.Outcome = protocol.OutcomeFailed
	default:
		result.Status, result.Sense, result.Data = response.Status, response.Sense, response.Data
		if len(result.Data) > int(cmd.AllocLen) {
			result.Data = result.Data[:cmd.AllocLen]
		}
	}
	return result
}
