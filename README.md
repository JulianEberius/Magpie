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

## Layout

- `Driver/MagpieController.*` is a hardware-less
  `IOUserSCSIParallelInterfaceController` that matches on `IOUserResources`.
  Target 0 is handed to `EmulatedDrive`. Every command is logged with the
  prefix `magpie:`, including its CDB bytes. Polling and bulk reads are
  logged only when their outcome changes.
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
- `HostApp/main.swift` activates or deactivates the dext.
- `Scripts/reload.sh` builds, installs and activates, then kills the old dext
  process (sudo). See "Reloading" below.

## Findings (2026-12-10, macOS 27.2, Apple Silicon, SIP enabled)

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

### 2. Blocker: transfers larger than one page fail (no IOMMU)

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
| 2352 bytes across a page boundary          | **EIO**           | ok (bounced)                |
| 14112 bytes inside one page                | ok                | ok                          |
| 16464 bytes, page-aligned (2 pages)        | **EIO**           | **EIO**                     |
| READ CD of 8+ sectors, TOC read of 64 KB   | **EIO**           | **EIO**                     |

macOS's TOC caching (`IOCDBlockStorageDriver`) starts with a 4-byte full-TOC
MSF header read. Only that exact request fails (`Tests/probes/tocsizes`), so
the kernel presumably turns it into a large internal read, which hits the
limit. Without the cached TOC, the CD driver falls back to READ DISC/TRACK
INFORMATION and publishes the media without a partition scheme.

Things tried that did not help:
- Single-segment, single-page limits (`IOMaximumSegmentCount* = 1`,
  `IOMaximumByteCount* = page`): the limits appear in the IORegistry, but the
  CD paths don't split their reads along them.
- A page alignment requirement in `UserGetDMASpecification`: IODMACommand then
  bounces misaligned buffers, which fixes transfers up to one page. Its bounce
  buffer for larger transfers is still not physically contiguous, even with a
  48-bit address mask.

Ways forward, none tried yet:
1. Find a provider or setting that gives the controller an IOMMU mapper.
2. Ask Apple (Feedback) whether `IOUserSCSIParallelInterfaceController` is
   meant to support virtual controllers, and how data for multi-segment
   transfers should reach a dext without DMA.
3. Drop the native-drive approach: offer the disc as an FSKit volume, or as
   files or an image. That loses XLD/Music compatibility for audio CDs.

### Smaller notes

- `SetDispatchQueue("InterruptQueue")` returns `kIOReturnBadArgument`,
  although the header says to create that queue. Only `AuxiliaryQueue` is named
  by a `QUEUENAME`. The dext carries on without it.
- The header says to return `kIOReturnFailure` to decline bundled task
  buffers, but DriverKit doesn't define it. The dext returns
  `kIOReturnUnsupported`.
- `drutil list` never shows the drive. Probably DiscRecording only lists
  authoring (burning) devices. Unverified.
- A dext's `CFBundleVersion` must be a valid kext version (at most 4 digits in
  the first component), or kernelmanagerd rejects it at activation.
- macOS loads the dext without an approval prompt in System Settings here.

## Reloading

Upgrading a dext that is in use doesn't stop the old one. kernelmanagerd logs
"Failed to terminate dext …, it is being replaced" and leaves it for the next
reboot. Meanwhile the old controller keeps the `IOUserResources` match, so the
new version never starts. `Scripts/reload.sh` therefore bumps a build counter,
installs and activates, then `sudo kill`s the old process. The kernel then
tears down the old controller and matches the new version.

```sh
Scripts/reload.sh
/usr/bin/log stream --predicate 'eventMessage CONTAINS "magpie:"'
ioreg -l -w0 -r -c IOUserSCSIParallelInterfaceController
make -C Tests/probes && Tests/probes/readtoc /dev/rdisk8
```

Remove it: `/Applications/Magpie.app/Contents/MacOS/Magpie deactivate`. While
the dext is in use, removal may only finish at the next reboot.
