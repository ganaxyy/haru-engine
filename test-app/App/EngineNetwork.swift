import Foundation

/// Performs the extensions' HTTP requests with URLSession. The host's OkHttp keeps the cookie jar
/// and follows redirects itself (so every hop gets its cookies), so this session stores no cookies,
/// follows no redirects and hands back bodies already decoded.
final class EngineNetwork: NSObject, URLSessionTaskDelegate, @unchecked Sendable {
    private let lock = NSLock()
    private var tasks: [Int64: URLSessionTask] = [:]

    private lazy var session: URLSession = {
        let configuration = URLSessionConfiguration.default
        configuration.httpCookieStorage = nil
        configuration.httpShouldSetCookies = false
        configuration.httpCookieAcceptPolicy = .never
        configuration.urlCache = nil
        configuration.requestCachePolicy = .reloadIgnoringLocalCacheData
        configuration.httpMaximumConnectionsPerHost = 6
        configuration.waitsForConnectivity = false
        return URLSession(configuration: configuration, delegate: self, delegateQueue: nil)
    }()

    private struct Request: Decodable {
        let id: String
        let url: String
        let method: String
        let headers: [[String]]
        let timeoutMillis: Int64
    }

    func fetch(id: Int64, meta: Data, body: Data?) {
        guard let request = try? JSONDecoder().decode(Request.self, from: meta),
              let url = URL(string: request.url) else {
            fail(id, code: "NETWORK", message: "Haru couldn't read the extension's request.")
            return
        }
        var urlRequest = URLRequest(url: url)
        urlRequest.httpMethod = request.method
        urlRequest.timeoutInterval = max(5, Double(request.timeoutMillis) / 1000)
        urlRequest.httpShouldHandleCookies = false
        for pair in request.headers where pair.count == 2 {
            let name = pair[0]
            // URLSession negotiates and decodes the content encoding itself.
            if name.caseInsensitiveCompare("Accept-Encoding") == .orderedSame { continue }
            if name.caseInsensitiveCompare("Content-Length") == .orderedSame { continue }
            urlRequest.addValue(pair[1], forHTTPHeaderField: name)
        }
        if let body, !body.isEmpty || ["POST", "PUT", "PATCH"].contains(request.method.uppercased()) {
            urlRequest.httpBody = body
        }

        let task = session.dataTask(with: urlRequest) { [weak self] data, response, error in
            guard let self else { return }
            let wasTracked = self.lock.withLock { self.tasks.removeValue(forKey: id) != nil }
            guard wasTracked else { return } // cancelled by the host
            if let error {
                let timedOut = (error as? URLError)?.code == .timedOut
                self.fail(id, code: timedOut ? "TIMEOUT" : "NETWORK", message: error.localizedDescription)
                return
            }
            guard let http = response as? HTTPURLResponse else {
                self.fail(id, code: "NETWORK", message: "No HTTP response from \(url.host() ?? url.absoluteString)")
                return
            }
            let meta: [String: Any] = [
                "id": String(id),
                "code": http.statusCode,
                "message": HTTPURLResponse.localizedString(forStatusCode: http.statusCode).capitalized,
                "headers": Self.headerPairs(http, url: url),
            ]
            self.reply(id, meta, body: data ?? Data())
        }
        lock.withLock { tasks[id] = task }
        task.resume()
    }

    func cancel(id: Int64) {
        let task = lock.withLock { tasks.removeValue(forKey: id) }
        task?.cancel()
    }

    // Redirects go back to OkHttp.
    func urlSession(_ session: URLSession, task: URLSessionTask, willPerformHTTPRedirection response: HTTPURLResponse,
                    newRequest request: URLRequest, completionHandler: @escaping (URLRequest?) -> Void) {
        completionHandler(nil)
    }

    // MARK: Replies

    private func fail(_ id: Int64, code: String, message: String) {
        let meta: [String: Any] = [
            "id": String(id),
            "code": 0,
            "message": "",
            "headers": [[String]](),
            "error": ["code": code, "message": message, "retryable": code != "NETWORK"],
        ]
        reply(id, meta, body: nil)
    }

    private func reply(_ id: Int64, _ meta: [String: Any], body: Data?) {
        let metaData = (try? JSONSerialization.data(withJSONObject: meta)) ?? Data("{}".utf8)
        metaData.withUnsafeBytes { metaRaw in
            let metaPointer = metaRaw.bindMemory(to: UInt8.self).baseAddress
            if let body {
                body.withUnsafeBytes { bodyRaw in
                    haru_jvm_fetch_result(id, metaPointer, Int32(metaRaw.count),
                                          bodyRaw.bindMemory(to: UInt8.self).baseAddress, Int32(bodyRaw.count))
                }
            } else {
                haru_jvm_fetch_result(id, metaPointer, Int32(metaRaw.count), nil, -1)
            }
        }
    }

    /// Response headers as name/value pairs. URLSession joins repeated headers with commas, which
    /// breaks Set-Cookie (cookie dates contain commas), so cookies are split back into one line each.
    private static func headerPairs(_ response: HTTPURLResponse, url: URL) -> [[String]] {
        var pairs: [[String]] = []
        for (key, value) in response.allHeaderFields {
            guard let name = key as? String, let text = value as? String else { continue }
            switch name.lowercased() {
            case "content-encoding", "content-length", "transfer-encoding":
                continue // the body is already decoded
            case "set-cookie":
                let cookies = HTTPCookie.cookies(withResponseHeaderFields: ["Set-Cookie": text], for: url)
                if cookies.isEmpty {
                    pairs.append([name, text])
                } else {
                    pairs += cookies.map { [name, setCookieLine($0)] }
                }
            default:
                pairs.append([name, text])
            }
        }
        return pairs
    }

    private static let cookieDate: DateFormatter = {
        let formatter = DateFormatter()
        formatter.locale = Locale(identifier: "en_US_POSIX")
        formatter.timeZone = TimeZone(identifier: "GMT")
        formatter.dateFormat = "EEE, dd MMM yyyy HH:mm:ss 'GMT'"
        return formatter
    }()

    private static func setCookieLine(_ cookie: HTTPCookie) -> String {
        var line = "\(cookie.name)=\(cookie.value)"
        // HTTPCookie prefixes a dot for Domain= cookies; host-only cookies have none.
        if cookie.domain.hasPrefix(".") { line += "; Domain=\(cookie.domain.dropFirst())" }
        line += "; Path=\(cookie.path)"
        if let expires = cookie.expiresDate { line += "; Expires=\(cookieDate.string(from: expires))" }
        if cookie.isSecure { line += "; Secure" }
        if cookie.isHTTPOnly { line += "; HttpOnly" }
        if let policy = cookie.sameSitePolicy { line += "; SameSite=\(policy.rawValue)" }
        return line
    }
}
