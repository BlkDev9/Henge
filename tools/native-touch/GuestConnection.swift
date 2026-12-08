import Darwin
import Foundation

/// One keep-alive HTTP/1.1 connection to Henge, dialled at `10.0.2.4:80`.
///
/// The touch companion is an ordinary client of the host, exactly like the sharing
/// agent, instead of borrowing the sharing helper's standard-I/O pipes. A single
/// socket carries every request in order: there is no per-message connection setup,
/// no JSON envelope over a pipe, and nothing to go stale when the helper restarts.
/// This replaces the earlier pipe multiplexer entirely.
final class GuestConnection: @unchecked Sendable {
    private let queue = DispatchQueue(label: "henge.touch.link")
    private var socket: Int32 = -1
    private var buffer = Data()
    private var aborted = false
    private let host: String
    private let port: UInt16
    /// Long enough for the host's 250 ms frame wait and a busy guest, short enough
    /// that a dead link is reported rather than hanging the setup.
    private static let ioTimeout: Int = 4

    init() {
        // A test (or a host with a forward) can point the link elsewhere.
        let environment = ProcessInfo.processInfo.environment
        host = environment["HENGE_TOUCH_HOST"].flatMap { $0.isEmpty ? nil : $0 } ?? "10.0.2.4"
        port = UInt16(environment["HENGE_TOUCH_PORT"] ?? "") ?? 80
    }

    /// Dial now; a failed dial is simply retried by the next request.
    func start() { queue.async { _ = self.connect() } }

    func close() {
        queue.sync { self.shutdown() }
    }

    func data(from url: URL) async throws -> (Data, URLResponse) {
        try await data(for: URLRequest(url: url))
    }

    func data(for request: URLRequest) async throws -> (Data, URLResponse) {
        try Task.checkCancellation()
        guard let url = request.url, url.scheme == "http", url.host == host,
              url.port == nil || url.port == Int(port) else {
            throw URLError(.cannotConnectToHost)
        }
        return try await withTaskCancellationHandler {
            try await withCheckedThrowingContinuation { (continuation: CheckedContinuation<(Data, URLResponse), Error>) in
                queue.async {
                    if self.aborted {
                        continuation.resume(throwing: CancellationError())
                        return
                    }
                    do {
                        continuation.resume(returning: try self.roundTrip(request, url))
                    } catch {
                        self.shutdown()
                        continuation.resume(throwing: self.aborted ? CancellationError() : error)
                    }
                }
            }
        } onCancel: {
            queue.async {
                self.aborted = true
                self.shutdown()
            }
        }
    }

    // MARK: - one request on the shared socket

    private func roundTrip(_ request: URLRequest, _ url: URL) throws -> (Data, URLResponse) {
        aborted = false
        if socket < 0, !connect() { throw URLError(.cannotConnectToHost) }
        let method = request.httpMethod ?? "GET"
        let body = request.httpBody ?? Data()
        guard body.count <= 64 * 1024 else { throw URLError(.cannotParseResponse) }
        let path = url.path.isEmpty ? "/" : url.path
        let head = "\(method) \(path) HTTP/1.1\r\nHost: \(host)\r\nContent-Length: \(body.count)\r\nConnection: keep-alive\r\n\r\n"
        var outbound = Data(head.utf8)
        outbound.append(body)
        try sendAll(outbound)
        let (status, payload, keepAlive) = try readResponse()
        guard let response = HTTPURLResponse(url: url, statusCode: status, httpVersion: "HTTP/1.1", headerFields: nil) else {
            throw URLError(.badServerResponse)
        }
        if !keepAlive { shutdown() }
        return (payload, response)
    }

    /// Reads one complete response. The host always sends `Content-Length`, so the
    /// body has an exact end and the next response can start in the same buffer.
    private func readResponse() throws -> (status: Int, body: Data, keepAlive: Bool) {
        let marker = Data("\r\n\r\n".utf8)
        while true {
            if let end = buffer.range(of: marker) {
                let head = String(decoding: buffer[buffer.startIndex..<end.lowerBound], as: UTF8.self)
                var status = 0
                var length = 0
                var keepAlive = true
                for (index, line) in head.split(separator: "\r\n", omittingEmptySubsequences: false).enumerated() {
                    if index == 0 {
                        let pieces = line.split(separator: " ")
                        guard pieces.count >= 2, let code = Int(pieces[1]) else {
                            throw URLError(.cannotParseResponse)
                        }
                        status = code
                    } else {
                        let lower = line.lowercased()
                        if lower.hasPrefix("content-length:") {
                            length = Int(line.dropFirst("content-length:".count).trimmingCharacters(in: .whitespaces)) ?? 0
                        } else if lower.hasPrefix("connection:"), lower.contains("close") {
                            keepAlive = false
                        }
                    }
                }
                guard length >= 0, length <= 8 << 20 else { throw URLError(.cannotParseResponse) }
                let bodyStart = buffer.distance(from: buffer.startIndex, to: end.upperBound)
                while buffer.count < bodyStart + length {
                    guard receive() else { throw URLError(.timedOut) }
                }
                let start = buffer.index(buffer.startIndex, offsetBy: bodyStart)
                let finish = buffer.index(start, offsetBy: length)
                let payload = Data(buffer[start..<finish])
                buffer = Data(buffer[finish...])
                return (status, payload, keepAlive)
            }
            guard buffer.count <= 256 * 1024 else { throw URLError(.cannotParseResponse) }
            guard receive() else { throw URLError(.timedOut) }
        }
    }

    // MARK: - the socket itself

    private func connect() -> Bool {
        shutdown()
        let fd = Darwin.socket(AF_INET, SOCK_STREAM, 0)
        guard fd >= 0 else { return false }
        var on: Int32 = 1
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, socklen_t(MemoryLayout<Int32>.size))
        var timeout = timeval(tv_sec: Self.ioTimeout, tv_usec: 0)
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, socklen_t(MemoryLayout<timeval>.size))
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, socklen_t(MemoryLayout<timeval>.size))
        var address = sockaddr_in()
        address.sin_family = sa_family_t(AF_INET)
        address.sin_port = port.bigEndian
        guard inet_pton(AF_INET, host, &address.sin_addr) == 1 else {
            Darwin.close(fd)
            return false
        }
        let connected = withUnsafePointer(to: &address) { pointer in
            pointer.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                Darwin.connect(fd, $0, socklen_t(MemoryLayout<sockaddr_in>.size))
            }
        }
        guard connected == 0 else {
            Darwin.close(fd)
            return false
        }
        socket = fd
        buffer.removeAll(keepingCapacity: true)
        return true
    }

    private func shutdown() {
        if socket >= 0 {
            Darwin.close(socket)
            socket = -1
        }
        buffer.removeAll(keepingCapacity: true)
    }

    private func sendAll(_ data: Data) throws {
        try data.withUnsafeBytes { raw in
            guard let base = raw.baseAddress else { return }
            var sent = 0
            while sent < raw.count {
                let written = Darwin.send(socket, base + sent, raw.count - sent, 0)
                if written < 0 {
                    if errno == EINTR { continue }
                    throw URLError(.cannotConnectToHost)
                }
                if written == 0 { throw URLError(.networkConnectionLost) }
                sent += written
            }
        }
    }

    /// True when more bytes arrived; false on EOF or a timeout.
    private func receive() -> Bool {
        guard socket >= 0 else { return false }
        var chunk = [UInt8](repeating: 0, count: 16384)
        let got = chunk.withUnsafeMutableBytes { piece in
            Darwin.recv(socket, piece.baseAddress, piece.count, 0)
        }
        if got > 0 {
            buffer.append(contentsOf: chunk[0..<got])
            return true
        }
        if got == 0 { return false }
        return errno == EINTR ? receive() : false
    }

    deinit { shutdown() }
}
