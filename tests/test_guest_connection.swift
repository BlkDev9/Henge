import Darwin
import Foundation

/// Exercises the keep-alive connection layer against a local HTTP server: ordered
/// pipelined requests on one socket, binary bodies, cancellation, timeout and EOF.
/// It needs no guest and no pipes; HENGE_TOUCH_HOST/PORT point it at 127.0.0.1.

/// A tiny HTTP/1.1 server on 127.0.0.1 that answers a few fixed paths.
private final class Server {
    let port: UInt16
    private let listener: Int32
    private let lock = NSLock()
    private var running = true

    init() throws {
        listener = Darwin.socket(AF_INET, SOCK_STREAM, 0)
        guard listener >= 0 else { throw URLError(.cannotConnectToHost) }
        var on: Int32 = 1
        setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &on, socklen_t(MemoryLayout<Int32>.size))
        var address = sockaddr_in()
        address.sin_family = sa_family_t(AF_INET)
        address.sin_port = 0
        inet_pton(AF_INET, "127.0.0.1", &address.sin_addr)
        let bound = withUnsafePointer(to: &address) { pointer in
            pointer.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                Darwin.bind(listener, $0, socklen_t(MemoryLayout<sockaddr_in>.size))
            }
        }
        guard bound == 0, Darwin.listen(listener, 8) == 0 else {
            Darwin.close(listener)
            throw URLError(.cannotConnectToHost)
        }
        var length = socklen_t(MemoryLayout<sockaddr_in>.size)
        _ = withUnsafeMutablePointer(to: &address) { pointer in
            pointer.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                getsockname(listener, $0, &length)
            }
        }
        port = UInt16(bigEndian: address.sin_port)
        Thread.detachNewThread { [weak self] in self?.acceptLoop() }
    }

    func stop() {
        lock.lock(); running = false; lock.unlock()
        Darwin.close(listener)
    }

    private func acceptLoop() {
        while true {
            lock.lock(); let alive = running; lock.unlock()
            if !alive { return }
            let client = Darwin.accept(listener, nil, nil)
            if client < 0 { return }
            Thread.detachNewThread { [weak self] in self?.serve(client) }
        }
    }

    private func serve(_ client: Int32) {
        defer { Darwin.close(client) }
        var buffer = Data()
        var chunk = [UInt8](repeating: 0, count: 4096)
        while true {
            let got = chunk.withUnsafeMutableBytes { Darwin.recv(client, $0.baseAddress, $0.count, 0) }
            if got <= 0 { return }
            buffer.append(contentsOf: chunk[0..<got])
            guard let end = buffer.range(of: Data("\r\n\r\n".utf8)) else { continue }
            let head = String(decoding: buffer[buffer.startIndex..<end.lowerBound], as: UTF8.self)
            var length = 0
            for line in head.split(separator: "\r\n") where line.lowercased().hasPrefix("content-length:") {
                length = Int(line.dropFirst("content-length:".count).trimmingCharacters(in: .whitespaces)) ?? 0
            }
            let bodyStart = buffer.distance(from: buffer.startIndex, to: end.upperBound)
            while buffer.count < bodyStart + length {
                let more = chunk.withUnsafeMutableBytes { Darwin.recv(client, $0.baseAddress, $0.count, 0) }
                if more <= 0 { return }
                buffer.append(contentsOf: chunk[0..<more])
            }
            buffer = Data(buffer[buffer.index(buffer.startIndex, offsetBy: bodyStart + length)...])
            let path = head.split(separator: " ").dropFirst().first.map(String.init) ?? "/"
            switch path {
            case "/report": send(client, 204, "No Content", Data("report".utf8))
            case "/slow": Thread.sleep(forTimeInterval: 8) // longer than the client's 4 s
            case "/eof": return
            default: send(client, 200, "OK", Data("metadata".utf8))
            }
        }
    }

    private func send(_ client: Int32, _ status: Int, _ reason: String, _ body: Data) {
        var reply = Data("HTTP/1.1 \(status) \(reason)\r\nServer: test\r\nContent-Length: \(body.count)\r\n\r\n".utf8)
        reply.append(body)
        reply.withUnsafeBytes { raw in
            guard let base = raw.baseAddress else { return }
            var sent = 0
            while sent < raw.count {
                let written = Darwin.send(client, base + sent, raw.count - sent, 0)
                if written <= 0 { return }
                sent += written
            }
        }
    }
}

@main
enum GuestConnectionCheck {
    static func main() async throws {
        let server = try Server()
        setenv("HENGE_TOUCH_HOST", "127.0.0.1", 1)
        setenv("HENGE_TOUCH_PORT", String(server.port), 1)
        defer { server.stop() }
        let base = URL(string: "http://127.0.0.1:\(server.port)")!

        let mode = CommandLine.arguments.count > 1 ? CommandLine.arguments[1] : "all"
        func run(_ name: String) async throws {
            if mode == "all" || mode == name { try await exercise(name, base) }
        }
        try await run("multiplex")
        try await run("cancel")
        try await run("timeout")
        try await run("eof")
        print("Guest keep-alive transport: ordered multiplex, binary bodies, cancellation, timeout and EOF passed")
    }

    private static func exercise(_ name: String, _ base: URL) async throws {
        let connection = GuestConnection()
        connection.start()
        switch name {
        case "multiplex":
            var report = URLRequest(url: base.appendingPathComponent("report"))
            report.httpMethod = "PUT"
            report.httpBody = Data((0..<36).map(UInt8.init))
            async let first = connection.data(from: base.appendingPathComponent("metadata"))
            async let second = connection.data(for: report)
            let (a, b) = try await (first, second)
            precondition(a.0 == Data("metadata".utf8))
            precondition(b.0 == Data("report".utf8))
            precondition((a.1 as? HTTPURLResponse)?.statusCode == 200)
            precondition((b.1 as? HTTPURLResponse)?.statusCode == 204)
        case "cancel":
            let operation = Task { try await connection.data(from: base.appendingPathComponent("slow")) }
            try await Task.sleep(for: .milliseconds(200))
            operation.cancel()
            do { _ = try await operation.value; preconditionFailure("cancelled request completed") }
            catch is CancellationError { }
        case "timeout":
            do {
                _ = try await connection.data(from: base.appendingPathComponent("slow"))
                preconditionFailure("request did not time out")
            } catch let error as URLError { precondition(error.code == .timedOut) }
        case "eof":
            do {
                _ = try await connection.data(from: base.appendingPathComponent("eof"))
                preconditionFailure("closed connection completed")
            } catch let error as URLError { precondition(error.code == .timedOut || error.code == .networkConnectionLost) }
        default:
            preconditionFailure("unknown test")
        }
        connection.close()
    }
}
