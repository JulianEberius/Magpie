# Magpie

Magpies collect shiny discs. This one makes the CD drive of a Linux machine
show up on a Mac as a local optical drive, so standard tools (XLD, Music,
`drutil`) can rip audio CDs from it.

## Planned design

```
XLD / Music
   │  (macOS's own IOSCSIMultimediaCommandsDevice, unchanged)
Magpie dext            DriverKit SCSI controller, one target that reports as a CD-ROM
   │  IOUserClient
Helper daemon          networking (dexts can't open sockets), Bonjour, reconnects
   │  TCP: CDB → data + status + sense
Linux daemon           runs each CDB against /dev/sr0 via SG_IO
```

Built so far: the dext, the daemon with its protocol (see "Daemon" below), and
a bridge in the host app in place of the helper daemon (see "Bridge" below).
The whole chain works on one Mac with the fake disc, including losing the
daemon during a read, see "Bridge". The host app is a menu bar app, see "Menu
bar app".

## Layout

- `Driver/MagpieController.*` is a hardware-less
  `IOUserSCSIParallelInterfaceController` that matches on `IOUserResources`.
  It declares itself a software controller, which needs macOS 27.3 (finding 4).
  Target 0 is handed to `EmulatedDrive`. Every command is logged with the
  prefix `magpie:`, including its CDB bytes. Polling and bulk reads are
  logged only when their outcome changes. A READ CD is also logged when it is
  the largest so far.
- `Driver/EmulatedDrive.*` is an MMC logical unit in plain C++ with no
  DriverKit code. It holds a fake **audio CD**: three tracks of pure tones
  (440, 554 and 659 Hz, an A major chord) lasting 10, 20 and 30 s, so ripped
  audio can be checked bit for bit. It implements INQUIRY, TEST UNIT READY,
  REQUEST SENSE, GET CONFIGURATION, GET EVENT STATUS NOTIFICATION, MODE SENSE(10)
  page 2A, READ CAPACITY, READ TOC formats 0/1/2 (including the old
  `cdb[9]` format bits that macOS still sends), READ DISC/TRACK INFORMATION,
  READ SUB-CHANNEL, READ CD and READ CD MSF (user data, C2, formatted Q),
  START STOP and PREVENT ALLOW. Test aid: a few polls after an eject, the
  disc goes back in.
- `Tests/drive_test.cpp` runs the same emulation on the host (`make -C Tests`).
  `--expected DIR` writes the reference PCM per track.
- `Tests/probes/` holds small tools that talk to the resulting `/dev/rdiskN`
  through the CD ioctls (`make -C Tests/probes`).
- `Daemon/` is the daemon and its wire protocol, in Go (see "Daemon" below).
- `Driver/MagpieUserClient.*` is the bridge's connection to the dext, and
  `Driver/MagpieBridge.h` describes its two calls.
- `HostApp/MenuApp.swift` is the menu bar app, `HostApp/Bridge.swift` the
  bridge, and `HostApp/main.swift` the entry point with the command-line modes.
- `Scripts/reload.sh` builds, installs and activates, then kills the old dext
  process (sudo). See "Reloading" below.

## Findings (Apple Silicon, SIP enabled)

**Status, 2026-12-11:** on macOS 27.3 the fake disc mounts as an Audio CD, its
tracks read bit for bit, and the Music app rips it (finding 4). Findings 1 to 3
were measured on macOS 27.2 on 2026-12-10 and 2026-12-11. Findings 2 and 3
describe a blocker that 27.3 removes, and the driver settings they mention are
no longer in the code.

### 1. A hardware-less SCSI controller dext works

- Automatic signing works. The *development* DriverKit profile includes
  `com.apple.developer.driverkit.family.scsicontroller` without a request to
  Apple. Distribution signing will still need the entitlement granted.
- It loads with SIP on: `MagpieController::start(IOUserResources) ok`.
- macOS attaches its whole optical stack to the invented target:

      IOUserResources
      └ MagpieController (IOUserSCSIParallelInterfaceController)
        └ IOSCSIParallelInterfaceDevice@0 → IOSCSITargetDevice
          └ IOSCSIHierarchicalLogicalUnit@0   "Magpie" / "Virtual CD-ROM"
            └ IOSCSIPeripheralDeviceType05
              └ IOCompactDiscServices
                └ IOCDBlockStorageDriver
                  └ IOCDMedia  (disk8, 4500 × 2352 bytes)

- Through the CD ioctls the fake disc reads correctly. All TOC formats come
  back right (tracks at 00:02:00, 00:12:00 and 00:32:00, lead-out at 01:02:00),
  and READ CD at LBA 750 returns the 554 Hz tone.

### 2. Blocker on macOS 27.2: transfers larger than one page fail (no IOMMU)

The disc never becomes an Audio CD. `IOCDMedia` gets no `TOC` property and no
`CD_partition_scheme`, so there are no `CD_DA` partitions, cddafs has nothing
to mount, and DiskArbitration ejects the "unreadable" disc.

The cause: `SCSIUserParallelTask` carries a **single** data address
(`fBufferIOVMAddr`). A PCI controller gets one contiguous IOVM range for any
buffer through its IOMMU (DART). With `IOUserResources` as provider there is no
mapper, and the kernel fails every transfer whose buffer spans more than one
physical segment before the dext sees it (EIO, nothing logged by the dext).

Evidence from `Tests/probes/pages` and `bigreads`:

| Transfer                                   | DMA spec: align 1 | align 16 KB (+ 48-bit mask) |
|--------------------------------------------|-------------------|-----------------------------|
| 2352 bytes inside a page                   | ok                | ok                          |
| 2352 bytes across a page boundary          | **EIO**           | ok status, **zeros**        |
| 14112 bytes inside one page                | ok                | ok                          |
| 16464 bytes, page-aligned (2 pages)        | **EIO**           | **EIO**                     |
| READ CD of 8+ sectors, TOC read of 64 KB   | **EIO**           | **EIO**                     |

These rows record the status of each read. Finding 3 checked the data: with
16 KB alignment an "ok" carries data only if the buffer starts on a page
boundary. The align 1 column has not been re-checked for data.

macOS's TOC caching (`IOCDBlockStorageDriver`) starts with a 4-byte full-TOC
MSF header read. When this was measured, only that exact request failed in
`Tests/probes/tocsizes`. Apple's source shows why: for a 4-byte full-TOC MSF
request, `IOSCSIMultimediaCommandsDevice::ReadTOC` reads 0xFFFE bytes into a
buffer of its own, which hits the limit. Without the cached TOC, the CD driver
falls back to READ DISC/TRACK INFORMATION and publishes the media without a
partition scheme.

Things tried that did not help:
- Single-segment, single-page limits (`IOMaximumSegmentCount* = 1`,
  `IOMaximumByteCount* = page`): the limits appear in the IORegistry, but the
  CD paths don't split their reads along them. Without the segment limit they
  do (finding 3).
- A page alignment requirement in `UserGetDMASpecification`: IODMACommand then
  bounces misaligned buffers, so transfers up to one page report success. But
  a bounced transfer returns zeros (finding 3). The bounce buffer for larger
  transfers is still not physically contiguous, even with a 48-bit address
  mask.

Ways forward as seen at the time (finding 4 is the answer to the second):
1. Find a provider or setting that gives the controller an IOMMU mapper.
2. Ask Apple (Feedback) whether `IOUserSCSIParallelInterfaceController` is
   meant to support virtual controllers, and how data for multi-segment
   transfers should reach a dext without DMA.
3. Drop the native-drive approach: offer the disc as an FSKit volume, or as
   files or an image. That loses XLD/Music compatibility for audio CDs.

### 3. macOS 27.2: a byte-count limit splits reads, but bounced transfers return zeros (2026-12-11)

The limits attempt above combined a byte-count limit with a segment-count limit
of 1. In Apple's published source, raw CD reads pass through
`IOBlockStorageDriver::breakUpRequest`. With a segment-count limit of 1 that
code cuts at every page boundary and rounds down to whole sectors, which leaves
nothing for a sector that straddles two pages.

So the driver set only `IOMaximumByteCountRead/Write` = 16384 (in the
personality in `Driver/Info.plist`, because `UserReportHBAConstraints` ignores
byte-count keys), kept 256 segments and kept the page alignment. Results:

- The limit arrives. `IOMaximumByteCountRead` = 16384 shows on the controller,
  on `IOSCSITargetDevice` and on `IOSCSIPeripheralDeviceType05`, which derives
  `IOMaximumBlockCountRead` = 8 from it.
- Reads are split. Reads of 7 to 400 sectors all report ok, and no READ CD
  above 14112 bytes (6 sectors) reaches the dext.
- The data is wrong. Whenever IODMACommand double-buffers a transfer, the read
  reports ok and returns zeros:

| Read (16 KB alignment, 16384-byte limit)        | Status | Data                 |
|-------------------------------------------------|--------|----------------------|
| 1 sector, buffer starts on a page boundary      | ok     | correct              |
| 1 sector, straddling a page boundary            | ok     | zeros                |
| 6 sectors, buffer starts on a page boundary     | ok     | correct              |
| 6 sectors inside one page, not at its start     | ok     | zeros                |
| 7 sectors, buffer starts on a page boundary     | ok     | 6 correct, 1 zeros   |
| 400 sectors, buffer starts on a page boundary   | ok     | 6 correct, 394 zeros |

Data arrives only when the buffer starts on a page boundary and fits in one
page, which is when IODMACommand does not double-buffer. A buffer prefilled
with 0xEE comes back as zeros, so the kernel copies a zeroed buffer over it.
The kernel side of the DriverKit bridge is not published. The likely cause:
the data the dext writes through `UserGetDataBuffer` goes to the original
buffer, and on completion IODMACommand copies its untouched bounce buffer over
it.

The TOC shows the same thing. Full-TOC MSF reads of 1024 to 16384 bytes work
from a page-aligned buffer. From a stack buffer (`tocsizes`) lengths 2, 6 and
8 now fail too: the dext answers them with GOOD, zeros arrive, and `ReadTOC`
rejects a TOC that claims no data.

Consequences:
- Without a mapper the controller can serve only buffers that start on a page
  boundary and fit in one page. Splitting doesn't help, because most fragments
  start inside a page.
- The alignment requirement turns an EIO into silent zeros, which is worse for
  a ripper. The driver is back at alignment 1 since finding 4.
- The probes now compare the returned bytes with single-sector reads into a
  page-aligned buffer (`Tests/probes/reference.h`).

The commands used, with the driver as it was then:

```sh
Scripts/reload.sh
ioreg -l -w0 | grep IOMaximumByteCount
make -C Tests/probes && Tests/probes/pages /dev/rdisk8 && Tests/probes/bigreads /dev/rdisk8
/usr/bin/log show --last 5m --predicate 'eventMessage CONTAINS "magpie: op 0xbe"'
```

### 4. macOS 27.3: as a software controller it works (2026-12-11)

macOS 27.3 adds software controllers to SCSIControllerDriverKit
([release notes](https://developer.apple.com/documentation/macos-release-notes/macos-27_3-release-notes),
and the class comment in `IOUserSCSIParallelInterfaceController.iig`):

- A controller declares itself one by setting `kIOPropertySoftwareIOKey`
  (`"Software I/O"`, an OSBoolean) through `UserSetHBAProperties()`. The key is
  only accepted while the controller initializes, so from
  `UserInitializeController`.
- Such a controller gets no DMA mappings. `fBufferIOVMAddr` of a task is 0, and
  the dext reaches the data through the new `UserCopyDataBuffer`. It returns
  the buffer at +1, as the now deprecated `UserGetDataBuffer` did.

In an [Apple forum thread](https://developer.apple.com/forums/thread/837879)
an Apple storage engineer describes the cause found in finding 2: the kernel
turns the buffer into one bus address and assumes a single segment, because a
DART would supply one, and Apple Silicon has no global DART. The developer
there has the same design (an iSCSI initiator whose controller attaches to
`IOUserResources`).

The driver now sets the key, uses `UserCopyDataBuffer`, asks for no DMA
alignment and sets no byte-count limit. It builds against the DriverKit 27.3
SDK with deployment target 27.3. Measured on macOS 27.3 (26C60) with Xcode 27.3
RC (27C47):

- The mode is active. `UserSetHBAProperties` returns success, the controller
  shows `"Software I/O" = Yes`, and the first data-in task has
  `fBufferIOVMAddr` 0.
- The TOC is cached. The 0xFFFE-byte full-TOC read reaches the dext and
  succeeds.
- The disc is an Audio CD. `IOCDMedia` gets an `IOCDPartitionScheme` with three
  `CD_DA` partitions, and cddafs mounts `/Volumes/Audio CD` with three track
  files.
- The audio is right. The audio data of all three mounted track files is
  identical, byte for byte, to the reference PCM from
  `Tests/drive_test --expected`.
- Buffers of any alignment and size work. `pages` returns correct data in all
  six cases. In `bigreads`, READ CD commands of up to 400 sectors (940800
  bytes) reach the dext in one piece and return correct data.
- One probe case still fails: in `tocsizes`, a 2-byte full-TOC MSF request
  returns EIO although the dext answers GOOD. Lengths 4, 6 and 8 work. The
  cause was not looked into; macOS itself starts with 4 bytes.

- Music rips it. Importing the disc in the Music app gave three tracks of 0:10,
  0:20 and 0:30 with rising tones. This was checked by ear and by the track
  lengths, not against the reference PCM.

Not checked yet: ripping with XLD, eject and re-insert, sleep and wake, and
reads from more than one client at a time.

```sh
DEVELOPER_DIR=/Applications/Xcode-27.3-RC.app/Contents/Developer Scripts/reload.sh
ioreg -r -c IOUserSCSIParallelInterfaceController -w0 -d1 | grep "Software I/O"
diskutil list external        # the Audio CD and its device, here disk10
make -C Tests/probes && Tests/probes/pages /dev/rdisk10 && Tests/probes/bigreads /dev/rdisk10
Tests/drive_test --expected /tmp/expected   # then compare with the audio data of the mounted files
```

### Smaller notes

- `SetDispatchQueue("InterruptQueue")` returns `kIOReturnBadArgument`,
  although the header says to create that queue. Only `AuxiliaryQueue` is named
  by a `QUEUENAME`. The dext carries on without it.
- The header says to return `kIOReturnFailure` to decline bundled task
  buffers, but DriverKit doesn't define it. The dext returns
  `kIOReturnUnsupported`.
- `drutil list` never shows the drive, also not on 27.3 with the disc mounted.
  Probably DiscRecording only lists authoring (burning) devices. Unverified.
- A dext's `CFBundleVersion` must be a valid kext version (at most 4 digits in
  the first component), or kernelmanagerd rejects it at activation.
- macOS loads the dext without an approval prompt in System Settings here.

## Daemon

`Daemon/` is a Go module without dependencies outside the standard library.

- `cmd/magpied` serves a drive on TCP port 9180 and announces it as
  `_magpie._tcp` over multicast DNS.
- `cmd/magpiectl` is a test client: `browse`, `info`, `toc`, `rip TRACK FILE`
  and `cdb` for a raw command.
- `protocol/` is the wire protocol, described in `Daemon/PROTOCOL.md`.
- `drive/` is the drive interface. Only `sg_linux.go` (SG_IO) is specific to a
  system, so a Windows daemon needs one more file of that kind.
- `drive/emulated` wraps `Driver/EmulatedDrive.cpp`, so the daemon can serve
  the same fake disc as the dext on a machine without a drive.
- `discovery/` announces and browses the service. It is a small mDNS responder
  of its own, IPv4 only.

The daemon passes on only read-type commands plus tray, lock and speed
control, and has no authentication.

```sh
make -C Daemon test                 # unit tests
make -C Daemon all emulated cross   # this machine, with the fake disc, Linux and Windows
Daemon/bin/magpied-emulated -device emulated &
Daemon/bin/magpiectl browse
Daemon/bin/magpiectl rip 1 /tmp/track01.pcm   # compare with Tests/drive_test --expected
```

Checked on this Mac (2026-12-11) with the fake disc: macOS's `dns-sd` finds the
service, and all three tracks ripped through the daemon are identical to the
reference PCM. **Not run yet: the Linux backend.** `sg_linux.go` compiles for
amd64, arm64 and arm, but has never talked to a drive. The Windows build
compiles and has no drive backend.

On the Linux machine: copy `Daemon/bin/linux-<arch>/magpied` over and run it as
a user who may open `/dev/sr0` (usually group `cdrom`).

## Bridge

A dext cannot open sockets, so the host app carries the commands:
`Magpie bridge HOST[:PORT]` connects to a daemon and to the dext.

- The app opens `MagpieUserClient` and registers an async callback. While it
  is registered, the controller sends every data-in and no-data command of the
  target to it as one callback, keeps the task pending, and completes it when
  the app calls back with status, sense and data. Up to 16 tasks can wait.
- Without a bridge, and after it leaves, the target is an empty drive
  (`EmulatedDrive` with `setDiscAvailable(false)`). Commands that were waiting
  complete with NOT READY, MEDIUM NOT PRESENT.
- Commands that send data to the drive are answered with ILLEGAL REQUEST in
  the dext and never forwarded.
- An abort or reset from the SCSI layer completes the waiting task with
  ABORTED COMMAND; a late answer from the bridge is dropped. So does a command
  the bridge reports as not delivered.
- No task is completed inline: every completion runs on a queue of its own
  (`completeLater`), see below.

Entitlements (found 2026-12-11 with Xcode 27.3 RC):

- `com.apple.developer.driverkit.userclient-access` on the app "requires
  approval from Apple" and cannot go in a development profile without it.
- For development the dext carries
  `com.apple.developer.driverkit.allow-any-userclient-access` instead. Xcode
  knows it as the capability "DriverKit Allow Any UserClient (development)".
  The profile has to be regenerated for it, which needs the Apple account in
  Xcode. With that done the signed dext carries the entitlement and the app
  can open the user client.

Checked on macOS 27.3 against `magpied-emulated` on the same Mac
(`Magpie bridge 127.0.0.1:19180`), 2026-12-11:

- The disc mounts as an Audio CD through dext, bridge and daemon, and all
  three tracks are identical to the reference PCM. The 64 KB TOC read and
  READ CD of up to 27 sectors went through the bridge.
- Stopping the bridge (SIGINT) detaches it cleanly and the dext answers as an
  empty drive again. macOS does not poll a drive that has a disc, so the old
  volume stays until the next read, which gets NOT READY and removes it.
- Starting the bridge again mounts the disc again.

**Losing the daemon during a read** works since build 18: the read fails
after about a second, the bridge exits, the disc is removed, and a new bridge
mounts it again. Until then the read hung until the dext process was killed.
What it took:

- `ParallelTaskCompletion` can block, and while it does the kernel calls back
  into the dext. Completing a failed read makes the kernel start removing the
  disc inside that call. So no completion may run on a queue the dext needs
  to answer the kernel.
- Completing from the user client's `ExternalMethod` left the whole dext stuck.
- Completing the local drive's NOT READY answer inline in
  `UserProcessParallelTask` blocked the controller's default queue: the kernel
  had retried the failed read while others were in flight. Even
  `IOServiceOpen` then hung.
- Now every completion goes through `completeLater` on its own queue: one per
  pending slot, and a pool of 16 for local answers.
- The kind of failure answer made no difference: SERVICE_DELIVERY_OR_TARGET_FAILURE
  (task status 0 or `kSCSITaskStatus_DeliveryFailure`) and CHECK CONDITION
  hung alike before the fix. The code answers ABORTED COMMAND 0B/08/00;
  delivery failure was not tried again after the fix.
- The dext's `os_log` lines were missing from `log show` for builds 15 to 17
  (cause unknown), so those were judged by behaviour and `ioreg`.

Not checked: timeouts and aborts with a real, slow drive; a network that
stalls without closing the connection; ripping with Music through the bridge.

## Menu bar app

`Magpie.app` started without arguments is a menu-bar-only app
(`HostApp/MenuApp.swift`). Its menu:

- shows whether the driver is loaded and activates or deactivates it;
- lists the `_magpie._tcp` services on the local network (`NWBrowser`);
- connects the bridge to the one you pick, remembers it, and reconnects to it
  every 3 seconds while it is on the network and the driver is loaded;
- "Disconnect" ends the bridge and forgets the source.

macOS does not poll a drive that has a disc. So when the bridge ends
(Disconnect, Quit, daemon lost) the app runs `diskutil eject` on the disc.
The bridge is gone by then, so the eject reaches only the dext's local empty
drive and not the real one.

The bridge watches its socket between commands and uses TCP keepalive (about
25 s), so it notices a lost daemon without waiting for the next command.

Checked on macOS 27.3 with `magpied-emulated -name magpietest` on the same Mac,
2026-12-11, the source preselected with
`defaults write at.wherethingsare.magpie source magpietest`:

- Launching the app mounts the disc within seconds; all three tracks are
  identical to the reference PCM.
- Killing the daemon with nothing reading removes the disc after about 10 s;
  starting it again mounts the disc again and a track is identical.
- Quitting the app (SIGTERM) during a read ends the read, removes the disc and
  leaves the dext idle.

**Not checked:** the menu itself was never clicked (picking a source,
Disconnect, the driver toggle, the status lines), and neither was the local
network permission prompt. The discovery was against this Mac's own daemon
only. With `Magpie bridge` on the command line, Ctrl-C during a running
command can print "Bridge ended" instead of "Bridge stopped".

The command line still works for scripts:
`Magpie activate | deactivate | bridge HOST[:PORT]`.

## Reloading

Upgrading a dext that is in use doesn't stop the old one. kernelmanagerd logs
"Failed to terminate dext …, it is being replaced" and leaves it for the next
reboot. Meanwhile the old controller keeps the `IOUserResources` match, so the
new version never starts. `Scripts/reload.sh` therefore bumps a build counter,
installs and activates, then `sudo kill`s the old process. The kernel then
tears down the old controller and matches the new version.

The script needs the DriverKit 27.3 SDK and stops if the selected Xcode has an
older one. To build with another Xcode, set `DEVELOPER_DIR` as in finding 4.
The disc's device number changes; `diskutil list external` shows it.

```sh
Scripts/reload.sh
/usr/bin/log stream --predicate 'eventMessage CONTAINS "magpie:"'
ioreg -l -w0 -r -c IOUserSCSIParallelInterfaceController
make -C Tests/probes && Tests/probes/readtoc /dev/rdisk8
```

Remove it: `/Applications/Magpie.app/Contents/MacOS/Magpie deactivate`. While
the dext is in use, removal may only finish at the next reboot.
