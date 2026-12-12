<img src="docs/icon.png" width="128" alt="Magpie, a magpie holding a CD">

# Magpie

Magpies collect shiny discs. This one makes the CD drive of a Linux machine
show up on a Mac as a local CD drive, over the network. Put a disc into the old
PC in the corner, and Music or any other Mac app plays and imports it as if
the drive were plugged into the Mac.

```
Music, XLD, Finder
   │  macOS's own CD driver, unchanged
Magpie driver        a virtual SCSI CD drive (DriverKit)
   │
Magpie app           menu bar app: finds drives on the network, carries the commands
   │  TCP
magpied              on the Linux machine: runs each command on the real drive
```

## Status

A first version that works for the author: audio CDs play and import in Music
through a PATA drive on a Debian machine. It has run on one Mac and one drive.
Data discs, other apps, sleep and wake, and a second Mac are untested.

## Requirements

- **Mac:** Apple Silicon, macOS 27.3 or later. The driver uses a kind of SCSI
  controller that macOS 27.3 introduced.
- **Linux:** a machine with an optical drive and systemd. Tested on Debian 12.
  Builds exist for amd64, arm64, 32-bit ARM (Raspberry Pi) and 32-bit x86.
- Both on the same local network.

## Install

### 1. Linux: the daemon

Download the archive for the machine from
[wherethingsare.at](https://wherethingsare.at/magpie.html) or from the
[releases](https://github.com/JulianEberius/Magpie/releases), then:

```sh
tar xzf magpied-0.1-linux-amd64.tar.gz
sudo sh magpied-0.1-linux-amd64/install.sh
```

| Archive                 | For                                               |
|-------------------------|---------------------------------------------------|
| `…-linux-amd64.tar.gz`  | 64-bit PCs                                        |
| `…-linux-arm64.tar.gz`  | 64-bit ARM, such as Raspberry Pi OS (64-bit)      |
| `…-linux-armhf.tar.gz`  | 32-bit ARM, such as Raspberry Pi OS (32-bit)      |
| `…-linux-386.tar.gz`    | 32-bit PCs                                        |

`uname -m` tells which one: `x86_64`, `aarch64`, `armv6l`/`armv7l`, or
`i686`.

The script installs `magpied` and the test client `magpiectl` to
`/usr/local/bin` and a systemd service that starts at boot. The service runs
as a throwaway user whose only extra right is the optical drive. Check it:

```sh
systemctl status magpied
journalctl -u magpied -n 20
```

Notes:

- The service takes the first `/dev/sr*` it can open. For another drive, set
  `-device /dev/sr1` in `/etc/systemd/system/magpied.service`.
- It expects the drive to belong to the group `cdrom`, as on Debian, Ubuntu
  and Raspberry Pi OS. Where the group has another name, change
  `SupplementaryGroups` in the unit.
- A firewall has to let in TCP port 9180, and UDP port 5353 (multicast DNS)
  for the Mac to find the drive.
- Remove it with `sudo sh install.sh remove`.

### 2. Mac: the app

1. Download `Magpie-0.1.zip` from
   [wherethingsare.at](https://wherethingsare.at/magpie.html), unzip it and
   move `Magpie.app` to the Applications folder. macOS only loads drivers from
   apps in that folder.
2. Open Magpie. It lives in the menu bar: a magpie's head next to a disc.
3. Click the icon, then **Activate Driver**. macOS asks you to allow the
   driver in System Settings → General → Login Items & Extensions → Driver
   Extensions.
4. Allow Magpie to find devices on the local network when macOS asks. Without
   that it cannot see the drive.
5. Click the icon again. The Linux machine is listed under "CD drives on the
   network"; switch it on.

A disc in the drive now shows up on the Mac like any CD. The popover shows
whether a disc is in, and **Eject** opens the real drive's tray. Magpie has to
keep running while you use the drive; Settings has "Open Magpie at login".

To remove it: Settings → **Deactivate Driver**, quit Magpie and delete the
app.

## Security

The daemon has no authentication and no encryption. Anyone who can reach port
9180 can read the disc and open the tray, so run it only on a network you
trust. It passes on read-type commands plus tray, lock and speed control;
commands that write to the drive are refused.

## Building

**Daemon** (Go 1.22 or later, no dependencies outside the standard library):

```sh
make -C Daemon test     # unit tests
make -C Daemon          # magpied and magpiectl for this machine, in Daemon/bin
make -C Daemon dist     # the Linux archives, in Daemon/dist
```

**Mac app and driver** (Xcode with the DriverKit 27.3 SDK, and
[xcodegen](https://github.com/yonaskolb/XcodeGen)):

```sh
Scripts/reload.sh       # development build: install, activate, restart the driver
Scripts/release.sh      # Developer ID build, notarized by Apple, zipped
```

Both need an Apple developer team with the DriverKit entitlements
(DriverKit, DriverKit Family SCSI Controller, DriverKit UserClient Access),
which Apple grants on request. To build under your own team, change
`DEVELOPMENT_TEAM` and the bundle IDs in `project.yml`, the driver's ID in
`HostApp/main.swift` and `HostApp/Magpie.entitlements`, and the team in
`Scripts/ExportOptions.plist`.

A fake audio CD is built in for development without a drive:
`make -C Daemon emulated` builds a daemon that serves three tracks of pure
tones, and `make -C Tests` runs the same emulation on the host.

## Layout

| Path        | What                                                              |
|-------------|-------------------------------------------------------------------|
| `Driver/`   | the driver extension: a software SCSI controller with one CD-ROM target, and the emulated drive |
| `HostApp/`  | the menu bar app, with the bridge between driver and daemon        |
| `Daemon/`   | `magpied`, `magpiectl`, the wire protocol ([PROTOCOL.md](Daemon/PROTOCOL.md)) and the systemd unit |
| `Tests/`    | host tests of the emulated drive, and probes that read a disc through the CD ioctls |
| `Scripts/`  | reload, release and the menu bar icon                              |
| `docs/`     | [development notes](docs/DEVELOPMENT.md): what was tried, measured and found on the way |

## Why macOS 27.3

A DriverKit SCSI controller without hardware could not move more than one
memory page per transfer on Apple Silicon before macOS 27.3, which made a
CD's table of contents unreadable. macOS 27.3 added "software controllers"
that copy data without DMA. The [development notes](docs/DEVELOPMENT.md) have
the measurements.

## Licence

Magpie is free software under the GNU General Public License, version 3 or
(at your option) any later version; see [LICENSE](LICENSE). It comes without
any warranty.

Copyright © 2026 Julian Eberius

## Vibe coded

Written with Claude Code, like its siblings Jay, Wren and Robin at
[wherethingsare.at](https://wherethingsare.at).
