# Magpie wire protocol, version 1

One TCP connection carries SCSI commands from a client (the Mac) to a daemon
that owns an optical drive. The reference implementation is `protocol/`.

## Discovery

The daemon announces the DNS-SD service `_magpie._tcp` over multicast DNS
(IPv4), with the TXT entry `v=1`. The instance name is the daemon's name. The
default port is 9180.

## Framing

Every message is a frame. Integers are big-endian.

| Bytes | Field                                   |
|-------|-----------------------------------------|
| 4     | length of the rest of the frame (1 + n) |
| 1     | message type                            |
| n     | payload                                 |

A frame's length is at most 4 MiB + 1024 bytes.

## Messages

**1 Hello**, client → daemon, first message on a connection.

| Bytes | Field            |
|-------|------------------|
| 4     | `MGPI`           |
| 2     | protocol version |

**2 Welcome**, daemon → client, the answer to Hello.

| Bytes | Field                                          |
|-------|------------------------------------------------|
| 2     | protocol version                               |
| 1 + a | length, then the daemon's name (UTF-8)         |
| 1 + b | length, then a description of the drive (UTF-8) |

**3 Command**, client → daemon.

| Bytes | Field                                                       |
|-------|-------------------------------------------------------------|
| 4     | tag, echoed in the result                                   |
| 1     | data direction: 0 none, 1 in (drive → client), 2 out        |
| 4     | timeout in ms; 0 means the daemon's default (30 s)          |
| 4     | for direction in: the most data the client accepts (≤ 4 MiB) |
| 1     | CDB length, 6 to 16                                         |
| c     | CDB                                                         |
| rest  | for direction out: the data                                 |

**4 Result**, daemon → client, one per command, in order.

| Bytes | Field                                                         |
|-------|---------------------------------------------------------------|
| 4     | tag                                                           |
| 1     | outcome: 0 completed, 1 the daemon could not reach the drive, 2 the drive timed out |
| 1     | SCSI status (valid for outcome 0)                             |
| 1 + s | sense length, then the sense data                             |
| rest  | for direction in: the data the drive returned                 |

**5 Error**, daemon → client: a UTF-8 text. The daemon closes the connection
after it. It is sent for a wrong protocol version or a malformed message.

## Rules

- A client sends one command and waits for its result. The daemon runs one
  command at a time on the drive, across all connections.
- The daemon passes on only commands that read from the disc or the drive, plus
  tray, lock and speed control (the list is `Allowed` in `drive/drive.go`), and
  never a command with data-out. A refused command gets outcome 0 with CHECK
  CONDITION and sense 5/20/00 (ILLEGAL REQUEST, invalid command operation
  code), so the client's SCSI stack treats it like a drive without that command.
- There is no authentication or encryption. Anyone who can reach the port can
  read the disc and open the tray.
