import Foundation

enum EngineError: LocalizedError {
    case notBundled
    case notRunning
    case failed(String)
    case rpc(code: String, message: String)
    case badReply

    var errorDescription: String? {
        switch self {
        case .notBundled: return "This build of Haru doesn't include the extension engine."
        case .notRunning: return "The extension engine isn't running."
        case .failed(let message): return message
        case .rpc(_, let message): return message
        case .badReply: return "The extension engine sent a reply Haru couldn't read."
        }
    }
}

/// The thread-safe side of the engine: JSON-RPC calls in flight, events, logs and extension HTTP.
/// The C bridge (haru_jvm.c) calls into it from Java threads.
final class EngineCore: @unchecked Sendable {
    static let shared = EngineCore()

    private let lock = NSLock()
    private var nextID: Int64 = 0
    private var pending: [Int64: CheckedContinuation<Data, Error>] = [:]
    private var eventHandler: (@Sendable (String, Any) -> Void)?
    /// Extension install and update jobs waiting for their end, by package name.
    private var jobWaiters: [String: CheckedContinuation<[String: Any], Error>] = [:]
    private var jobProgress: [String: @Sendable (String, Double?) -> Void] = [:]

    let network = EngineNetwork()

    func setEventHandler(_ handler: @escaping @Sendable (String, Any) -> Void) {
        lock.withLock { eventHandler = handler }
    }

    // MARK: Start

    /// Boots the VM and the host. Blocks for the whole boot: call it off the main thread.
    func start(options: [String], config: String) -> String? {
        let owned = options.map { strdup($0) }
        defer { owned.forEach { free($0) } }
        let pointers: [UnsafePointer<CChar>?] = owned.map { $0.map { UnsafePointer($0) } }
        let callbacks = haru_callbacks(
            complete: engineComplete,
            emit: engineEmit,
            fetch: engineFetch,
            fetch_cancel: engineFetchCancel,
            log: engineLog
        )
        let error = pointers.withUnsafeBufferPointer { buffer in
            haru_jvm_start(buffer.baseAddress, Int32(buffer.count), config, callbacks)
        }
        guard let error else { return nil }
        defer { free(error) }
        return String(cString: error)
    }

    var isRunning: Bool { haru_jvm_is_running() != 0 }

    // MARK: Calls

    /// One JSON-RPC call. Returns the `result` (JSON object, array, string, number or NSNull).
    func call(_ method: String, params: Any = [String: Any]()) async throws -> Any {
        guard isRunning else { throw EngineError.notRunning }
        let id: Int64 = lock.withLock {
            nextID += 1
            return nextID
        }
        let request = try JSONSerialization.data(withJSONObject: ["id": String(id), "method": method, "params": params])
        let reply: Data = try await withTaskCancellationHandler {
            try await withCheckedThrowingContinuation { (continuation: CheckedContinuation<Data, Error>) in
                lock.withLock { pending[id] = continuation }
                let status = request.withUnsafeBytes { raw in
                    haru_jvm_call(id, raw.bindMemory(to: UInt8.self).baseAddress, Int32(raw.count))
                }
                if status != 0 { take(id)?.resume(throwing: EngineError.notRunning) }
            }
        } onCancel: {
            // The host answers the original call with CANCELLED.
            Task.detached { _ = try? await EngineCore.shared.call("rpc.cancel", params: ["id": String(id)]) }
        }
        guard let object = try JSONSerialization.jsonObject(with: reply, options: [.fragmentsAllowed]) as? [String: Any] else {
            throw EngineError.badReply
        }
        if let error = object["error"] as? [String: Any] {
            let code = error["code"] as? String ?? "INTERNAL"
            if code == "CANCELLED" { throw CancellationError() }
            throw EngineError.rpc(code: code, message: error["message"] as? String ?? code)
        }
        return object["result"] ?? NSNull()
    }

    /// A call whose result is decoded as `T`.
    func call<T: Decodable>(_ method: String, params: Any = [String: Any](), as type: T.Type) async throws -> T {
        let result = try await call(method, params: params)
        let data = try JSONSerialization.data(withJSONObject: result, options: [.fragmentsAllowed])
        do {
            return try JSONDecoder().decode(T.self, from: data)
        } catch {
            throw EngineError.failed("The extension engine's answer to \(method) didn't fit: \(error)")
        }
    }

    /// Runs an extension job (`ext.install`, `ext.update`) and waits for it to finish. Returns the
    /// installed extension. Progress goes to `progress` (phase, fraction).
    func runJob(_ method: String, params: [String: Any], pkgName: String,
                progress: (@Sendable (String, Double?) -> Void)? = nil) async throws -> [String: Any] {
        try await withCheckedThrowingContinuation { (continuation: CheckedContinuation<[String: Any], Error>) in
            lock.withLock {
                jobWaiters.removeValue(forKey: pkgName)?.resume(throwing: CancellationError())
                jobWaiters[pkgName] = continuation
                jobProgress[pkgName] = progress
            }
            Task {
                do {
                    _ = try await self.call(method, params: params)
                } catch {
                    self.finishJob(pkgName, .failure(error))
                }
            }
        }
    }

    private func finishJob(_ pkgName: String, _ result: Result<[String: Any], Error>) {
        let waiter: CheckedContinuation<[String: Any], Error>? = lock.withLock {
            jobProgress[pkgName] = nil
            return jobWaiters.removeValue(forKey: pkgName)
        }
        waiter?.resume(with: result)
    }

    fileprivate func complete(_ id: Int64, _ data: Data) {
        take(id)?.resume(returning: data)
    }

    private func take(_ id: Int64) -> CheckedContinuation<Data, Error>? {
        lock.withLock { pending.removeValue(forKey: id) }
    }

    fileprivate func event(_ data: Data) {
        guard let object = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
              let name = object["event"] as? String else { return }
        let payload = object["data"] ?? NSNull()
        if name == "ext.progress", let job = payload as? [String: Any], let pkg = job["pkgName"] as? String {
            let phase = job["phase"] as? String ?? ""
            switch phase {
            case "DONE":
                finishJob(pkg, .success(job["extension"] as? [String: Any] ?? [:]))
            case "FAILED":
                let error = job["error"] as? [String: Any]
                finishJob(pkg, .failure(EngineError.rpc(code: error?["code"] as? String ?? "FAILED",
                                                        message: error?["message"] as? String ?? "The extension couldn't be installed.")))
            default:
                let report = lock.withLock { jobProgress[pkg] }
                report?(phase, job["fraction"] as? Double)
            }
        }
        let handler = lock.withLock { eventHandler }
        handler?(name, payload)
    }
}

// MARK: - C callbacks (no captures: they reach the shared core)

private let engineComplete: haru_complete_fn = { id, bytes, length in
    guard let bytes, length >= 0 else { return }
    EngineCore.shared.complete(id, Data(bytes: bytes, count: Int(length)))
}

private let engineEmit: haru_emit_fn = { bytes, length in
    guard let bytes, length >= 0 else { return }
    EngineCore.shared.event(Data(bytes: bytes, count: Int(length)))
}

private let engineFetch: haru_fetch_fn = { id, meta, metaLength, body, bodyLength in
    guard let meta, metaLength >= 0 else { return }
    let metaData = Data(bytes: meta, count: Int(metaLength))
    let bodyData: Data? = (body != nil && bodyLength >= 0) ? Data(bytes: body!, count: Int(bodyLength)) : nil
    EngineCore.shared.network.fetch(id: id, meta: metaData, body: bodyData)
}

private let engineFetchCancel: haru_fetch_cancel_fn = { id in
    EngineCore.shared.network.cancel(id: id)
}

private let engineLog: haru_log_fn = { line in
    guard let line else { return }
    EngineLog.shared.append(String(cString: line))
}

// MARK: - Log

/// The engine's own messages plus everything Java prints (stdout and stderr go to a file).
final class EngineLog: @unchecked Sendable {
    static let shared = EngineLog()

    let fileURL: URL = URL.cachesDirectory.appending(path: "engine/engine.log")
    private let lock = NSLock()
    private var redirected = false

    /// Sends this process's stdout and stderr to the log file (Java's System.out and System.err).
    func redirectStandardStreams() {
        lock.withLock {
            guard !redirected else { return }
            redirected = true
            try? FileManager.default.createDirectory(at: fileURL.deletingLastPathComponent(), withIntermediateDirectories: true)
            let fd = open(fileURL.path, O_WRONLY | O_CREAT | O_TRUNC, 0o644)
            guard fd >= 0 else { return }
            setvbuf(stdout, nil, _IOLBF, 0)
            dup2(fd, STDOUT_FILENO)
            dup2(fd, STDERR_FILENO)
            close(fd)
        }
    }

    func append(_ text: String) {
        let line = text.hasSuffix("\n") ? text : text + "\n"
        lock.withLock {
            FileHandle.standardError.write(Data(line.utf8))
        }
    }

    /// The last `limit` bytes of the log.
    func tail(limit: Int = 60_000) -> String {
        guard let handle = try? FileHandle(forReadingFrom: fileURL) else { return "" }
        defer { try? handle.close() }
        let size = (try? handle.seekToEnd()) ?? 0
        let start = size > UInt64(limit) ? size - UInt64(limit) : 0
        try? handle.seek(toOffset: start)
        let data = (try? handle.readToEnd()) ?? Data()
        return String(decoding: data, as: UTF8.self)
    }
}
