// The bridge carries SCSI commands from the dext to a Magpie daemon and the
// answers back. A dext cannot open sockets, so this runs in the app.
//
// DriverConnection mirrors Driver/MagpieBridge.h, DaemonConnection mirrors
// Daemon/PROTOCOL.md.

import Foundation
import IOKit

struct BridgeError: Error, CustomStringConvertible {
    let description: String
    init(_ text: String) { description = text }
}

/// One SCSI command from the dext.
struct DriverCommand {
    let tag: UInt32
    let cdb: [UInt8]
    let dataLength: Int      // data-in bytes wanted
    let timeoutMs: UInt32
}

/// The drive's answer, or the fact that the command did not reach it.
struct CommandResult {
    var delivered = true
    var status: UInt8 = 0
    var sense: [UInt8] = []
    var data: [UInt8] = []
}

// MARK: - Dext side

final class DriverConnection {
    private var connection: io_connect_t = 0
    private let port: IONotificationPortRef
    private let queue: DispatchQueue
    private let onCommand: (DriverCommand) -> Void

    /// Opens the dext's user client and registers for commands. `onCommand`
    /// runs on `queue`, one command at a time.
    init(queue: DispatchQueue, onCommand: @escaping (DriverCommand) -> Void) throws {
        self.queue = queue
        self.onCommand = onCommand

        let service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceNameMatching("MagpieController"))
        guard service != 0 else { throw BridgeError("the Magpie driver is not loaded") }
        defer { IOObjectRelease(service) }
        var result = IOServiceOpen(service, mach_task_self_, 0, &connection)
        guard result == kIOReturnSuccess else {
            throw BridgeError("opening the driver failed: 0x\(String(UInt32(bitPattern: result), radix: 16))")
        }

        port = IONotificationPortCreate(kIOMainPortDefault)
        IONotificationPortSetDispatchQueue(port, queue)
        let callback: IOAsyncCallback = { refcon, _, arguments, count in
            guard let refcon, let arguments, count >= 6 else { return }
            let me = Unmanaged<DriverConnection>.fromOpaque(refcon).takeUnretainedValue()
            let scalar = { (i: Int) in UInt64(UInt(bitPattern: arguments[i])) }
            var cdb = [UInt8](repeating: 0, count: 16)
            for i in 0..<8 {
                cdb[i] = UInt8(truncatingIfNeeded: scalar(1) >> (8 * UInt64(i)))
                cdb[8 + i] = UInt8(truncatingIfNeeded: scalar(2) >> (8 * UInt64(i)))
            }
            let length = min(max(Int(scalar(3)), 6), 16)
            me.onCommand(DriverCommand(tag: UInt32(truncatingIfNeeded: scalar(0)), cdb: Array(cdb[..<length]),
                                       dataLength: Int(scalar(4)), timeoutMs: UInt32(truncatingIfNeeded: scalar(5))))
        }
        var reference = [UInt64](repeating: 0, count: Int(kOSAsyncRef64Count))
        reference[Int(kIOAsyncCalloutFuncIndex)] = UInt64(UInt(bitPattern: unsafeBitCast(callback, to: Int.self)))
        reference[Int(kIOAsyncCalloutRefconIndex)] = UInt64(UInt(bitPattern: Unmanaged.passUnretained(self).toOpaque()))
        result = IOConnectCallAsyncScalarMethod(connection, 0 /* kMagpieBridgeRegister */, IONotificationPortGetMachPort(port),
                                                &reference, UInt32(kOSAsyncRef64Count), nil, 0, nil, nil)
        guard result == kIOReturnSuccess else {
            IOServiceClose(connection)
            throw BridgeError("registering with the driver failed: 0x\(String(UInt32(bitPattern: result), radix: 16))")
        }
    }

    /// Completes a command. The layout is struct MagpieBridgeCompletion (48 bytes), then the data.
    func complete(tag: UInt32, result: CommandResult) {
        var bytes = [UInt8](repeating: 0, count: 48)
        withUnsafeBytes(of: tag) { bytes.replaceSubrange(0..<4, with: $0) }
        bytes[4] = result.delivered ? 0 : 1
        bytes[5] = result.status
        let sense = result.sense.prefix(32)
        bytes[6] = UInt8(sense.count)
        bytes.replaceSubrange(8..<8 + sense.count, with: sense)
        withUnsafeBytes(of: UInt32(result.data.count)) { bytes.replaceSubrange(40..<44, with: $0) }
        bytes.append(contentsOf: result.data)
        let status = IOConnectCallStructMethod(connection, 1 /* kMagpieBridgeComplete */, bytes, bytes.count, nil, nil)
        // kIOReturnNotFound: the dext gave up on the command meanwhile (abort or reset).
        if status != kIOReturnSuccess && status != kIOReturnNotFound {
            print("completing a command failed: 0x\(String(UInt32(bitPattern: status), radix: 16))")
        }
    }

    func close() {
        IOServiceClose(connection)
        IONotificationPortDestroy(port)
    }
}

// MARK: - Daemon side

/// A blocking connection to a Magpie daemon; use it from one queue.
final class DaemonConnection {
    private var fd: Int32 = -1
    private var tag: UInt32 = 0
    private(set) var name = ""
    private(set) var drive = ""

    init(host: String, port: UInt16) throws {
        var hints = addrinfo()
        hints.ai_socktype = SOCK_STREAM
        var list: UnsafeMutablePointer<addrinfo>?
        guard getaddrinfo(host, String(port), &hints, &list) == 0, let first = list else {
            throw BridgeError("cannot resolve \(host)")
        }
        defer { freeaddrinfo(list) }
        var info: UnsafeMutablePointer<addrinfo>? = first
        while let candidate = info, fd < 0 {
            let s = socket(candidate.pointee.ai_family, candidate.pointee.ai_socktype, candidate.pointee.ai_protocol)
            if s >= 0 {
                var on: Int32 = 1
                setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &on, socklen_t(MemoryLayout<Int32>.size))
                setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &on, socklen_t(MemoryLayout<Int32>.size))
                // Notice a daemon that vanished without closing within about 25 s.
                var idle: Int32 = 10, interval: Int32 = 5, count: Int32 = 3
                setsockopt(s, SOL_SOCKET, SO_KEEPALIVE, &on, socklen_t(MemoryLayout<Int32>.size))
                setsockopt(s, IPPROTO_TCP, TCP_KEEPALIVE, &idle, socklen_t(MemoryLayout<Int32>.size))
                setsockopt(s, IPPROTO_TCP, TCP_KEEPINTVL, &interval, socklen_t(MemoryLayout<Int32>.size))
                setsockopt(s, IPPROTO_TCP, TCP_KEEPCNT, &count, socklen_t(MemoryLayout<Int32>.size))
                if connect(s, candidate.pointee.ai_addr, candidate.pointee.ai_addrlen) == 0 { fd = s } else { Darwin.close(s) }
            }
            info = candidate.pointee.ai_next
        }
        guard fd >= 0 else { throw BridgeError("cannot connect to \(host):\(port): \(String(cString: strerror(errno)))") }

        setTimeout(seconds: 10)
        try send(type: 1, payload: Array("MGPI".utf8) + [0, 1])
        let (type, payload) = try receive()
        if type == 5 { throw BridgeError("daemon: \(String(decoding: payload, as: UTF8.self))") }
        guard type == 2, payload.count >= 4 else { throw BridgeError("unexpected answer to hello") }
        let nameLength = Int(payload[2])
        guard payload.count >= 4 + nameLength else { throw BridgeError("malformed welcome") }
        name = String(decoding: payload[3..<3 + nameLength], as: UTF8.self)
        let driveLength = Int(payload[3 + nameLength])
        guard payload.count >= 4 + nameLength + driveLength else { throw BridgeError("malformed welcome") }
        drive = String(decoding: payload[(4 + nameLength)..<(4 + nameLength + driveLength)], as: UTF8.self)
    }

    func close() {
        watch?.cancel()   // its cancel handler closes the socket
        if watch == nil, fd >= 0 { Darwin.close(fd) }
        watch = nil
        fd = -1
    }

    private var watch: DispatchSourceRead?

    /// Makes a blocked `execute` fail now. Safe from any thread.
    func interrupt() {
        let descriptor = fd
        if descriptor >= 0 { shutdown(descriptor, SHUT_RDWR) }
    }

    /// Calls `onLost` on `queue` when the daemon closes the connection while
    /// no command is running. `queue` must be the one `execute` is called on.
    func watchForLoss(on queue: DispatchQueue, onLost: @escaping (String) -> Void) {
        let descriptor = fd
        let source = DispatchSource.makeReadSource(fileDescriptor: descriptor, queue: queue)
        source.setEventHandler {
            // Between commands the daemon sends nothing, so anything readable
            // here is the end of the connection or an error.
            var byte: UInt8 = 0
            let n = recv(descriptor, &byte, 1, MSG_PEEK | MSG_DONTWAIT)
            if n == 0 {
                onLost("the daemon closed the connection")
            } else if n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR {
                onLost("the connection to the daemon was lost: \(String(cString: strerror(errno)))")
            }
        }
        source.setCancelHandler { Darwin.close(descriptor) }
        source.resume()
        watch = source
    }

    /// Runs one command on the daemon's drive. Throws when the connection is lost.
    func execute(_ command: DriverCommand) throws -> CommandResult {
        tag &+= 1
        var payload = [UInt8]()
        payload.append(contentsOf: bigEndian(tag))
        payload.append(command.dataLength > 0 ? 1 : 0)
        payload.append(contentsOf: bigEndian(command.timeoutMs))
        payload.append(contentsOf: bigEndian(UInt32(command.dataLength)))
        payload.append(UInt8(command.cdb.count))
        payload.append(contentsOf: command.cdb)
        // The daemon enforces the command's timeout; allow for the network on top.
        setTimeout(seconds: Int(command.timeoutMs == 0 ? 30_000 : command.timeoutMs) / 1000 + 10)
        try send(type: 3, payload: payload)
        let (type, answer) = try receive()
        if type == 5 { throw BridgeError("daemon: \(String(decoding: answer, as: UTF8.self))") }
        guard type == 4, answer.count >= 7, answer.count >= 7 + Int(answer[6]),
              answer[0..<4].elementsEqual(bigEndian(tag)) else { throw BridgeError("malformed result") }
        let senseLength = Int(answer[6])
        return CommandResult(delivered: answer[4] == 0, status: answer[5],
                             sense: Array(answer[7..<7 + senseLength]), data: Array(answer[(7 + senseLength)...]))
    }

    private func bigEndian(_ value: UInt32) -> [UInt8] {
        [UInt8(value >> 24), UInt8(value >> 16 & 0xFF), UInt8(value >> 8 & 0xFF), UInt8(value & 0xFF)]
    }

    private func setTimeout(seconds: Int) {
        var time = timeval(tv_sec: seconds, tv_usec: 0)
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &time, socklen_t(MemoryLayout<timeval>.size))
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &time, socklen_t(MemoryLayout<timeval>.size))
    }

    private func send(type: UInt8, payload: [UInt8]) throws {
        let frame = bigEndian(UInt32(payload.count + 1)) + [type] + payload
        var sent = 0
        while sent < frame.count {
            let n = frame[sent...].withUnsafeBytes { Darwin.send(fd, $0.baseAddress, $0.count, 0) }
            guard n > 0 else { throw BridgeError("sending to the daemon failed: \(String(cString: strerror(errno)))") }
            sent += n
        }
    }

    private func receive(count: Int) throws -> [UInt8] {
        var bytes = [UInt8](repeating: 0, count: count)
        var got = 0
        while got < count {
            let n = bytes[got...].withUnsafeMutableBytes { recv(fd, $0.baseAddress, $0.count, 0) }
            guard n > 0 else { throw BridgeError(n == 0 ? "the daemon closed the connection" : "receiving from the daemon failed: \(String(cString: strerror(errno)))") }
            got += n
        }
        return bytes
    }

    private func receive() throws -> (UInt8, [UInt8]) {
        let head = try receive(count: 5)
        let length = Int(head[0]) << 24 | Int(head[1]) << 16 | Int(head[2]) << 8 | Int(head[3])
        guard length >= 1, length <= (4 << 20) + 1024 else { throw BridgeError("frame length out of range") }
        return (head[4], try receive(count: length - 1))
    }
}

// MARK: - Bridge

/// Connects the dext to one daemon until either side goes away.
final class Bridge: @unchecked Sendable {
    private let queue = DispatchQueue(label: "magpie.bridge")
    private var driver: DriverConnection?
    private let daemon: DaemonConnection
    private let onEnd: (String) -> Void

    var daemonName: String { daemon.name }
    var driveDescription: String { daemon.drive }

    /// `onEnd` is called once, with the reason, when the daemon is lost.
    init(host: String, port: UInt16, onEnd: @escaping (String) -> Void) throws {
        self.onEnd = onEnd
        daemon = try DaemonConnection(host: host, port: port)
        do {
            driver = try DriverConnection(queue: queue) { [unowned self] command in self.handle(command) }
        } catch {
            daemon.close()
            throw error
        }
        daemon.watchForLoss(on: queue) { [unowned self] reason in
            guard self.driver != nil else { return }
            self.stopOnQueue()
            self.onEnd(reason)
        }
    }

    private func handle(_ command: DriverCommand) {
        guard let driver else { return }
        do {
            driver.complete(tag: command.tag, result: try daemon.execute(command))
        } catch {
            driver.complete(tag: command.tag, result: CommandResult(delivered: false))
            stopOnQueue()   // the dext then answers as an empty drive
            onEnd("\(error)")
        }
    }

    /// Ends the bridge; the dext then answers as an empty drive. From any
    /// thread but the bridge's own queue. `onEnd` may still be called.
    func stop() {
        daemon.interrupt()   // do not wait for a command that is running
        queue.sync { stopOnQueue() }
    }

    private func stopOnQueue() {
        driver?.close()
        driver = nil
        daemon.close()
    }
}
