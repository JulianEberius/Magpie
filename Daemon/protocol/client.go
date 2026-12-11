package protocol

import (
	"errors"
	"fmt"
	"net"
	"time"
)

// Client is a connection to a Magpie daemon. It runs one command at a time.
type Client struct {
	conn    net.Conn
	Welcome Welcome
	tag     uint32
}

func Dial(addr string, timeout time.Duration) (*Client, error) {
	conn, err := net.DialTimeout("tcp", addr, timeout)
	if err != nil {
		return nil, err
	}
	c := &Client{conn: conn}
	conn.SetDeadline(time.Now().Add(timeout))
	if err := WriteFrame(conn, TypeHello, EncodeHello()); err != nil {
		conn.Close()
		return nil, err
	}
	typ, p, err := ReadFrame(conn)
	if err == nil && typ == TypeError {
		err = errors.New("daemon: " + string(p))
	} else if err == nil && typ != TypeWelcome {
		err = fmt.Errorf("unexpected message type %d", typ)
	}
	if err == nil {
		c.Welcome, err = DecodeWelcome(p)
	}
	if err != nil {
		conn.Close()
		return nil, err
	}
	conn.SetDeadline(time.Time{})
	return c, nil
}

func (c *Client) Close() error { return c.conn.Close() }

// Execute sends one command and waits for its result.
func (c *Client) Execute(cmd Command) (Result, error) {
	c.tag++
	cmd.Tag = c.tag
	if err := WriteFrame(c.conn, TypeCommand, cmd.Encode()); err != nil {
		return Result{}, err
	}
	typ, p, err := ReadFrame(c.conn)
	if err != nil {
		return Result{}, err
	}
	switch typ {
	case TypeResult:
		r, err := DecodeResult(p)
		if err == nil && r.Tag != cmd.Tag {
			err = fmt.Errorf("result for tag %d, expected %d", r.Tag, cmd.Tag)
		}
		return r, err
	case TypeError:
		return Result{}, errors.New("daemon: " + string(p))
	}
	return Result{}, fmt.Errorf("unexpected message type %d", typ)
}
