// magpiectl talks to a Magpie daemon from the command line, for testing.
package main

import (
	"encoding/binary"
	"encoding/hex"
	"flag"
	"fmt"
	"os"
	"strconv"
	"strings"
	"time"

	"magpie/discovery"
	"magpie/protocol"
)

const sectorBytes = 2352

func usage() {
	fmt.Fprint(os.Stderr, `usage: magpiectl [-addr host:port] command

  browse              list the daemons announced on the local network
  info                the daemon's name, its drive and the drive's INQUIRY data
  toc                 the disc's tracks
  rip TRACK FILE      write a track's audio (16-bit little-endian stereo PCM) to FILE
  cdb DIR LEN HEX     send a raw command: DIR is none, in or out... "in 36 12 00 00 00 24 00"

Without -addr, the first daemon found on the network is used.
`)
	os.Exit(2)
}

func fatal(format string, args ...any) {
	fmt.Fprintf(os.Stderr, "magpiectl: "+format+"\n", args...)
	os.Exit(1)
}

func main() {
	addr := flag.String("addr", "", "daemon address, host:port")
	flag.Usage = usage
	flag.Parse()
	args := flag.Args()
	if len(args) == 0 {
		usage()
	}

	if args[0] == "browse" {
		services, err := discovery.Browse(protocol.ServiceType, 1500*time.Millisecond)
		if err != nil {
			fatal("%v", err)
		}
		for _, s := range services {
			fmt.Printf("%-30s %s\n", s.Name, strings.Join(s.Addrs, " "))
		}
		if len(services) == 0 {
			fatal("no daemon found")
		}
		return
	}

	candidates := []string{*addr}
	if *addr == "" {
		services, err := discovery.Browse(protocol.ServiceType, 1500*time.Millisecond)
		if err != nil || len(services) == 0 {
			fatal("no daemon found on the network; pass -addr")
		}
		candidates = services[0].Addrs // a daemon on several networks: use the first address that answers
	}
	var client *protocol.Client
	var err error
	for _, candidate := range candidates {
		if client, err = protocol.Dial(candidate, 3*time.Second); err == nil {
			break
		}
	}
	if err != nil {
		fatal("%v", err)
	}
	defer client.Close()

	switch {
	case args[0] == "info" && len(args) == 1:
		info(client)
	case args[0] == "toc" && len(args) == 1:
		for _, t := range readTOC(client) {
			if t.number == 0xAA {
				fmt.Printf("lead-out  LBA %6d\n", t.lba)
			} else {
				fmt.Printf("track %2d  LBA %6d  %s\n", t.number, t.lba, map[bool]string{false: "audio", true: "data"}[t.data])
			}
		}
	case args[0] == "rip" && len(args) == 3:
		rip(client, args[1], args[2])
	case args[0] == "cdb" && len(args) >= 4:
		raw(client, args[1:])
	default:
		usage()
	}
}

// run executes a command and fails on anything but GOOD.
func run(client *protocol.Client, cdb []byte, allocLen int) []byte {
	cmd := protocol.Command{CDB: cdb}
	if allocLen > 0 {
		cmd.Direction, cmd.AllocLen = protocol.DirIn, uint32(allocLen)
	}
	result, err := client.Execute(cmd)
	if err != nil {
		fatal("%v", err)
	}
	if result.Outcome != protocol.OutcomeCompleted {
		fatal("opcode 0x%02x: %s", cdb[0], map[uint8]string{protocol.OutcomeFailed: "the daemon could not reach the drive", protocol.OutcomeTimeout: "the drive timed out"}[result.Outcome])
	}
	if result.Status != 0 {
		fatal("opcode 0x%02x: status 0x%02x, sense %s", cdb[0], result.Status, describeSense(result.Sense))
	}
	return result.Data
}

func describeSense(sense []byte) string {
	if len(sense) >= 14 && sense[0]&0x7E == 0x70 {
		return fmt.Sprintf("%x/%02x/%02x", sense[2]&0x0F, sense[12], sense[13])
	}
	return hex.EncodeToString(sense)
}

func info(client *protocol.Client) {
	fmt.Printf("daemon:  %s (protocol %d)\n", client.Welcome.Name, client.Welcome.Version)
	fmt.Printf("drive:   %s\n", client.Welcome.Drive)
	data := run(client, []byte{0x12, 0, 0, 0, 36, 0}, 36)
	if len(data) >= 36 {
		fmt.Printf("inquiry: type 0x%02x, vendor %q, product %q, revision %q\n", data[0]&0x1F,
			strings.TrimSpace(string(data[8:16])), strings.TrimSpace(string(data[16:32])), strings.TrimSpace(string(data[32:36])))
	}
}

type track struct {
	number uint8 // 0xAA is the lead-out
	lba    uint32
	data   bool
}

func readTOC(client *protocol.Client) []track {
	const alloc = 4 + 100*8
	data := run(client, []byte{0x43, 0, 0, 0, 0, 0, 0, alloc >> 8, alloc & 0xFF, 0}, alloc) // format 0, LBA
	// The TOC says how long it is. A drive may report the whole buffer as
	// transferred (seen with a MATSHITA CW-8124 through SG_IO), so do not go
	// by the number of bytes received.
	if len(data) >= 2 {
		if length := int(binary.BigEndian.Uint16(data)) + 2; length < len(data) {
			data = data[:length]
		}
	}
	var tracks []track
	for off := 4; off+8 <= len(data); off += 8 {
		tracks = append(tracks, track{number: data[off+2], lba: binary.BigEndian.Uint32(data[off+4:]), data: data[off+1]&0x04 != 0})
	}
	if len(tracks) < 2 {
		fatal("the TOC has no tracks")
	}
	return tracks
}

func rip(client *protocol.Client, which, path string) {
	number, err := strconv.Atoi(which)
	if err != nil {
		usage()
	}
	tracks := readTOC(client)
	for i, t := range tracks[:len(tracks)-1] {
		if int(t.number) != number {
			continue
		}
		if t.data {
			fatal("track %d is a data track", number)
		}
		file, err := os.Create(path)
		if err != nil {
			fatal("%v", err)
		}
		const chunk = 27 // sectors per READ CD, just under 64 KB
		start := time.Now()
		for lba, end := t.lba, tracks[i+1].lba; lba < end; {
			n := min(chunk, end-lba)
			// READ CD: expected sector type CD-DA, user data only.
			cdb := []byte{0xBE, 0x04, byte(lba >> 24), byte(lba >> 16), byte(lba >> 8), byte(lba), byte(n >> 16), byte(n >> 8), byte(n), 0x10, 0, 0}
			data := run(client, cdb, int(n)*sectorBytes)
			if len(data) != int(n)*sectorBytes {
				fatal("READ CD at LBA %d returned %d bytes, expected %d", lba, len(data), int(n)*sectorBytes)
			}
			if _, err := file.Write(data); err != nil {
				fatal("%v", err)
			}
			lba += n
		}
		if err := file.Close(); err != nil {
			fatal("%v", err)
		}
		sectors := tracks[i+1].lba - t.lba
		fmt.Printf("track %d: %d sectors, %d bytes in %v\n", number, sectors, int(sectors)*sectorBytes, time.Since(start).Round(time.Millisecond))
		return
	}
	fatal("no track %d on the disc", number)
}

func raw(client *protocol.Client, args []string) {
	length, err := strconv.Atoi(args[1])
	if err != nil {
		usage()
	}
	cdb, err := hex.DecodeString(strings.Join(args[2:], ""))
	if err != nil || len(cdb) < 6 || len(cdb) > 16 {
		fatal("the CDB must be 6 to 16 hex bytes")
	}
	cmd := protocol.Command{CDB: cdb}
	switch args[0] {
	case "in":
		cmd.Direction, cmd.AllocLen = protocol.DirIn, uint32(length)
	case "out":
		cmd.Direction, cmd.DataOut = protocol.DirOut, make([]byte, length)
	case "none":
	default:
		usage()
	}
	result, err := client.Execute(cmd)
	if err != nil {
		fatal("%v", err)
	}
	fmt.Printf("outcome %d, status 0x%02x, sense %s, %d bytes\n", result.Outcome, result.Status, describeSense(result.Sense), len(result.Data))
	if len(result.Data) > 0 {
		fmt.Print(hex.Dump(result.Data[:min(len(result.Data), 256)]))
	}
}
