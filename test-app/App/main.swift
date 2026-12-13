import Foundation

// End-to-end test of the engine on the iOS simulator: boots OpenJ9 with the extension host, adds
// an extension repository, installs an extension, and reads a title through it, the way Haru does.
// Prints one line per step and "TEST OK" or "TEST FAILED" at the end; the exit status says the same.

setvbuf(stdout, nil, _IOLBF, 0)

let repoURL = ProcessInfo.processInfo.environment["TEST_REPO"] ?? "https://raw.githubusercontent.com/keiyoushi/extensions/repo/index.min.json"
let extensionPkg = ProcessInfo.processInfo.environment["TEST_EXTENSION"] ?? "eu.kanade.tachiyomi.extension.all.mangadex"
let sourceLang = ProcessInfo.processInfo.environment["TEST_LANG"] ?? "en"

let testStart = Date()

func say(_ text: String) {
    print(String(format: "[test %7.1f] ", Date().timeIntervalSince(testStart)) + text)
}

func fail(_ text: String) -> Never {
    print("[test] FAILED: \(text)")
    print("TEST FAILED")
    exit(1)
}

func seconds(since start: Date) -> String {
    String(format: "%.2f s", Date().timeIntervalSince(start))
}

@discardableResult
func step<T>(_ name: String, _ body: () async throws -> T) async -> T {
    say("\(name)...")
    let start = Date()
    do {
        let value = try await body()
        say("\(name): ok (\(seconds(since: start)))")
        return value
    } catch {
        fail("\(name): \(error.localizedDescription) (\(seconds(since: start)))")
    }
}

func footprintMB() -> Double {
    var info = task_vm_info_data_t()
    var count = mach_msg_type_number_t(MemoryLayout<task_vm_info_data_t>.size / MemoryLayout<integer_t>.size)
    let result = withUnsafeMutablePointer(to: &info) { pointer in
        pointer.withMemoryRebound(to: integer_t.self, capacity: Int(count)) {
            task_info(mach_task_self_, task_flavor_t(TASK_VM_INFO), $0, &count)
        }
    }
    return result == KERN_SUCCESS ? Double(info.phys_footprint) / 1_048_576 : -1
}

// A stuck step fails the run instead of holding the simulator until the job limit.
let watchdogMinutes = Double(ProcessInfo.processInfo.environment["TEST_TIMEOUT_MINUTES"] ?? "") ?? 20
DispatchQueue.global().asyncAfter(deadline: .now() + watchdogMinutes * 60) {
    fail("timed out after \(Int(watchdogMinutes)) minutes")
}

func runTest() async -> Never {
    guard let home = Bundle.main.url(forResource: "jre", withExtension: nil),
          let jar = Bundle.main.url(forResource: "oneechan-host", withExtension: "jar", subdirectory: "host") else {
        fail("the runtime is not in the app bundle")
    }

    let fileManager = FileManager.default
    let data = URL.applicationSupportDirectory.appending(path: "engine")
    let cache = URL.cachesDirectory.appending(path: "engine")
    let tmp = URL.temporaryDirectory.appending(path: "engine")
    for directory in [data, cache, tmp] {
        try? fileManager.createDirectory(at: directory, withIntermediateDirectories: true)
    }

    var options = [
        "-Djava.class.path=\(jar.path)",
        "-Djava.io.tmpdir=\(tmp.path)",
        "-Duser.home=\(data.path)",
        "-Xmx512m",
        "-Djava.awt.headless=true",
        "-Dfile.encoding=UTF-8",
        "-Djava.home=\(home.path)",
        // debug.* self-tests (graphics conformance below).
        "-Doneechan.diagnostics=true",
    ]
    if let text = try? String(contentsOf: home.appending(path: "lib/oneechan-jvm.options"), encoding: .utf8) {
        for raw in text.split(whereSeparator: \.isNewline) {
            let line = raw.trimmingCharacters(in: .whitespaces)
            if line.isEmpty || line.hasPrefix("#") { continue }
            options.append(line
                .replacingOccurrences(of: "${dataDir}", with: data.path)
                .replacingOccurrences(of: "${cacheDir}", with: cache.path)
                .replacingOccurrences(of: "${tmpDir}", with: tmp.path)
                .replacingOccurrences(of: "${javaHome}", with: home.path))
        }
    } else {
        say("no oneechan-jvm.options in the runtime; using defaults")
    }
    let config = String(decoding: try! JSONSerialization.data(withJSONObject: ["dataDir": data.path, "cacheDir": cache.path, "tmpDir": tmp.path]), as: UTF8.self)

    let core = EngineCore.shared
    core.setEventHandler { name, payload in
        if name == "ext.progress", let job = payload as? [String: Any] {
            say("  progress \(job["phase"] ?? "") \(job["fraction"] ?? "")")
        } else if name != "net.fetch" {
            say("  event \(name)")
        }
    }

    say("memory before boot: \(Int(footprintMB())) MB; booting")
    let bootStart = Date()
    if let problem = core.start(options: options, config: config) {
        fail("boot: \(problem)")
    }
    say("boot: ok (\(seconds(since: bootStart))), memory \(Int(footprintMB())) MB")

    let hello = await step("host.hello") { try await core.call("host.hello") as? [String: Any] ?? [:] }
    say("  jvm \(hello["jvm"] ?? "?"), host \(hello["hostVersion"] ?? "?"), extension lib \(hello["libVersionMin"] ?? "?")-\(hello["libVersionMax"] ?? "?")")
    await step("host.init") { try await core.call("host.init", params: ["nativeNet": true]) }

    // android.graphics on the app's CoreGraphics backend (haru_graphics.c), checked by the host's own suite.
    let graphics = await step("debug.graphicsSelfTest") { try await core.call("debug.graphicsSelfTest") as? [String: Any] ?? [:] }
    say("  backend \(graphics["backend"] ?? "?"), native \(graphics["nativeAvailable"] ?? "?"): \(graphics["summary"] ?? "")")
    var graphicsFailures = 0
    for result in graphics["results"] as? [[String: Any]] ?? [] where result["passed"] as? Bool == false && result["skipped"] as? Bool != true {
        graphicsFailures += 1
        say("  graphics FAIL \(result["name"] ?? "?"): \(result["detail"] ?? "")")
    }
    if graphics["backend"] as? String != "native" { graphicsFailures += 1000 }

    // app.cash.quickjs on JavaScriptCore (haru_js.c), checked by the host's QuickJs conformance suite.
    let javascript = await step("debug.jsSelfTest") { try await core.call("debug.jsSelfTest", params: ["bench": true]) as? [String: Any] ?? [:] }
    say("  engine \(javascript["engine"] ?? "?"): \(javascript["summary"] ?? "")")
    var jsFailures = 0
    for result in javascript["results"] as? [[String: Any]] ?? [] {
        let passed = result["passed"] as? Bool
        if passed == false && result["skipped"] as? Bool != true {
            jsFailures += 1
            say("  js FAIL \(result["name"] ?? "?"): \(result["detail"] ?? "")")
        } else if let name = result["name"] as? String, name.hasPrefix("bench") || name.hasPrefix("limits") {
            say("  js \(name): \(result["detail"] ?? result["millis"] ?? "")")
        }
    }
    if javascript["engine"] as? String != "javascriptcore" { jsFailures += 1000 }
    say("  stacks: caller \(javascript["callerStackBytes"] ?? "?") B, worker \(javascript["workerStackBytes"] ?? "?") B")
    for timing in javascript["timings"] as? [[String: Any]] ?? [] {
        say("  js bench \(timing["name"] ?? "?"): \(timing["millis"] ?? "?") ms x\(timing["runs"] ?? "?")")
    }

    await step("repo.add") { try await core.call("repo.add", params: ["url": repoURL]) }
    let available = await step("ext.listAvailable") {
        try await core.call("ext.listAvailable", params: ["includeNsfw": true]) as? [[String: Any]] ?? []
    }
    say("  \(available.count) extensions available")
    guard let target = available.first(where: { $0["pkgName"] as? String == extensionPkg }) else {
        fail("\(extensionPkg) is not in the repository")
    }

    let installed = await step("ext.install \(extensionPkg)") {
        try await core.runJob("ext.install", params: ["pkgName": extensionPkg, "repoIndexUrl": target["repoIndexUrl"] ?? repoURL], pkgName: extensionPkg)
    }
    if installed["isTrusted"] as? Bool == false,
       let code = (installed["versionCode"] as? NSNumber)?.int64Value, let hash = installed["signatureHash"] as? String {
        await step("ext.trust") { try await core.call("ext.trust", params: ["pkgName": extensionPkg, "versionCode": code, "signatureHash": hash]) }
    }
    say("memory after install: \(Int(footprintMB())) MB")

    let sources = await step("source.list") { try await core.call("source.list") as? [[String: Any]] ?? [] }
    say("  \(sources.count) sources")
    guard let source = sources.first(where: { $0["lang"] as? String == sourceLang }) ?? sources.first,
          let sourceID = source["id"] as? String else {
        fail("the extension has no sources")
    }
    say("  using \(source["name"] ?? "?") (\(source["lang"] ?? "?")) \(sourceID)")

    let filters = await step("source.filters") { try await core.call("source.filters", params: ["sourceId": sourceID]) as? [Any] ?? [] }
    say("  \(filters.count) filters")
    let preferences = await step("source.preferences") { try await core.call("source.preferences", params: ["sourceId": sourceID]) as? [Any] ?? [] }
    say("  \(preferences.count) preferences")

    let popular = await step("source.popular") {
        try await core.call("source.popular", params: ["sourceId": sourceID, "page": 1]) as? [String: Any] ?? [:]
    }
    let mangas = popular["mangas"] as? [[String: Any]] ?? []
    say("  \(mangas.count) titles, next page \(popular["hasNextPage"] ?? "?")")
    guard let manga = mangas.first else { fail("popular returned no titles") }
    say("  first: \(manga["title"] ?? "?")")

    let search = await step("source.search") {
        try await core.call("source.search", params: ["sourceId": sourceID, "page": 1, "query": "solo"]) as? [String: Any] ?? [:]
    }
    say("  \((search["mangas"] as? [Any])?.count ?? 0) results for \"solo\"")

    if let thumbnail = manga["thumbnailUrl"] as? String, !thumbnail.isEmpty {
        let cover = await step("source.fetchCover") {
            try await core.call("source.fetchCover", params: ["sourceId": sourceID, "url": thumbnail]) as? [String: Any] ?? [:]
        }
        say("  cover \(cover["mimeType"] ?? "?") \(cover["size"] ?? 0) bytes")
    }

    let update = await step("source.mangaUpdate") {
        try await core.call("source.mangaUpdate", params: ["sourceId": sourceID, "manga": manga, "fetchDetails": true, "fetchChapters": true]) as? [String: Any] ?? [:]
    }
    let chapters = update["chapters"] as? [[String: Any]] ?? []
    say("  \(chapters.count) chapters; status \((update["manga"] as? [String: Any])?["status"] ?? "?")")
    guard let chapter = chapters.first else { fail("the title has no chapters") }

    let pages = await step("source.pages") {
        try await core.call("source.pages", params: ["sourceId": sourceID, "chapter": chapter]) as? [[String: Any]] ?? []
    }
    say("  \(pages.count) pages")
    guard let page = pages.first else { fail("the chapter has no pages") }

    let image = await step("source.fetchImage") {
        try await core.call("source.fetchImage", params: ["sourceId": sourceID, "page": page]) as? [String: Any] ?? [:]
    }
    say("  page \(image["mimeType"] ?? "?") \(image["size"] ?? 0) bytes")
    guard let size = image["size"] as? Int, size > 1000 else { fail("the page image is empty") }

    // A few pages in parallel, as the reader prefetches them.
    let parallelStart = Date()
    await withTaskGroup(of: Int.self) { group in
        for page in pages.prefix(4) {
            group.addTask {
                let result = try? await core.call("source.fetchImage", params: ["sourceId": sourceID, "page": page]) as? [String: Any]
                return result?["size"] as? Int ?? 0
            }
        }
        var sizes: [Int] = []
        for await size in group { sizes.append(size) }
        say("parallel fetchImage x\(sizes.count): \(sizes) (\(seconds(since: parallelStart)))")
    }

    say("memory at the end: \(Int(footprintMB())) MB")
    print(graphicsFailures == 0 ? "GRAPHICS OK" : "GRAPHICS FAILED (\(graphicsFailures))")
    print(jsFailures == 0 ? "JS OK" : "JS FAILED (\(jsFailures))")
    print("TEST OK")
    exit(0)
}

await runTest()
