// SPDX-License-Identifier: GPL-2.0-only
// The app's state and the jobs it runs through the engine's C interface (capi.h).
import AppKit
import Foundation
import ImageIO

/// The Film setting; the raw value is the label shown.
enum FilmChoice: String, CaseIterable, Identifiable {
    case auto = "Auto", slide = "Slide", negative = "Negative"
    var id: String { rawValue }
}

/// One line of the log, at one of the engine's levels (CS_DEBUG ... CS_ERROR_LEVEL).
struct LogLine: Identifiable {
    let id = UUID()
    let level: Int32
    let text: String
}

/// Shared with the C callbacks: the cancel flag and where progress goes. `cancelled` is set
/// on the main thread and read by the job's thread and the engine's progress callback, so it
/// is kept behind a lock (the Windows app's is volatile, the Linux app's std::atomic).
final class JobContext: @unchecked Sendable {
    weak var model: ScannerModel?
    private let lock = NSLock()
    private var cancelledValue = false
    var cancelled: Bool {
        get { lock.withLock { cancelledValue } }
        set { lock.withLock { cancelledValue = newValue } }
    }
    init(model: ScannerModel) { self.model = model }
}

/// The app's state and its jobs. Lives on the main thread; the engine calls block, so each
/// job runs on a background queue (run(_:_:)) and hands its results back with
/// DispatchQueue.main.async.
@MainActor
final class ScannerModel: ObservableObject {
    // settings: the folder, keepRaw, simulate and simulateStrip are kept between launches
    // (UserDefaults); the scan settings start afresh at each launch
    @Published var folder: URL { didSet { UserDefaults.standard.set(folder.path, forKey: "folder"); refreshFiles() } }
    @Published var name = ""
    @Published var film: FilmChoice = .auto
    @Published var step = 1                 // resolution: the scanner's maximum divided by this (1 = full)
    @Published var rotate = 0               // degrees clockwise: 0, 90, 180, 270
    @Published var dust = true              // infrared dust removal (B&W: from the picture)
    @Published var color = true
    // Exposure in half stops on top of the metered exposure (0 = Auto). Not saved: each launch
    // starts at Auto, like the other scan settings.
    @Published var exposureHalfStops = 0
    static let exposures: [(halfStops: Int, label: String)] = [
        (-4, "−2 stops (darker)"), (-3, "−1½ stops"), (-2, "−1 stop"), (-1, "−½ stop"), (0, "Auto (metered)"),
        (1, "+½ stop"), (2, "+1 stop"), (3, "+1½ stops"), (4, "+2 stops (brighter)"),
    ]
    @Published var simulate = UserDefaults.standard.bool(forKey: "simulate") {
        didSet { UserDefaults.standard.set(simulate, forKey: "simulate") }
    }
    /// Off: a scan saves only the finished picture (NAME.tif). On: also the raw scan and
    /// infrared, so it can be processed again later (NAME.tif raw, NAME_final.tif finished).
    @Published var keepRaw = UserDefaults.standard.bool(forKey: "keepRaw") {
        didSet { UserDefaults.standard.set(keepRaw, forKey: "keepRaw") }
    }
    @Published var simulateStrip = UserDefaults.standard.bool(forKey: "simulateStrip") {
        didSet { UserDefaults.standard.set(simulateStrip, forKey: "simulateStrip") }
    }

    // state
    @Published var busy = false             // a job is running: one at a time
    @Published var stage = ""
    @Published var fraction: Double = -1    // the job's progress 0...1; < 0 unknown
    /// The last check's result; nil when the scanner wasn't found.
    @Published var status: cs_status? {
        didSet {  // kept after the scanner goes, so the menus don't change under the user
            guard let s = status, s.max_dpi > 0 else { return }
            maxDpi = Int(s.max_dpi)
            mountAdapter = Self.mountAdapter(Self.string(s.scanner))
        }
    }
    /// The last scanner's full resolution (the LS-40's until one has been found): the
    /// Resolution menu offers it divided by 1 to 10, the steps the scanner can take.
    @Published private(set) var maxDpi = 2900
    /// The last scanner's slide mount adapter: MA-20 on the LS-40, MA-21 on the LS-50 and LS-5000.
    @Published private(set) var mountAdapter = "MA-20"
    /// The slide mount adapter's name for a scanner name; "" (none found yet) counts as the LS-40.
    nonisolated static func mountAdapter(_ scanner: String) -> String {
        scanner.isEmpty || scanner.contains("LS-40") ? "MA-20" : "MA-21"
    }
    @Published var statusText = "Press Check to find the scanner."
    @Published var log: [LogLine] = []
    @Published var shown: URL?              // the picture in the viewer
    @Published var files: [URL] = []        // the folder's pictures, newest first (refreshFiles)
    @Published var lastError: String?       // shown in an alert while set
    @Published var errorTitle = "Something went wrong"
    @Published var showLog = false          // hidden at launch
    @Published var showThumbnails = false   // the strip of recent scans, hidden at launch
    /// Batch scanning (Scanner > Batch Scan Slides): each slide put in the slide mount adapter is scanned
    /// with the settings as they were when it started, which stay locked until it stops.
    @Published private(set) var batch = false
    @Published private(set) var batchCount = 0
    private var launched = false  // checkOnLaunch has run

    private var job: JobContext?  // the running job, for Cancel
    private var checkWhenIdle = false  // look at the scanner again once the running job has ended

    init() {
        let saved = UserDefaults.standard.string(forKey: "folder")
        let pictures = FileManager.default.urls(for: .picturesDirectory, in: .userDomainMask).first!
        folder = saved.map { URL(fileURLWithPath: $0) } ?? pictures.appendingPathComponent("FrameForty")
        try? FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
        installLogCallback()
        refreshFiles()
    }

    // MARK: engine plumbing

    /// The engine logs from any thread; lines are added on the main thread. The model lives as
    /// long as the app, so it's passed unretained.
    private func installLogCallback() {
        let ctx = Unmanaged.passUnretained(self).toOpaque()
        cs_set_log_callback({ ctx, level, msg in
            guard let ctx = ctx, let msg = msg else { return }
            let model = Unmanaged<ScannerModel>.fromOpaque(ctx).takeUnretainedValue()
            let text = String(cString: msg)
            DispatchQueue.main.async { model.append(level, text) }
        }, ctx)
    }

    /// Adds a line to the log, keeping the last 2000.
    private func append(_ level: Int32, _ text: String) {
        log.append(LogLine(level: level, text: text))
        if log.count > 2000 { log.removeFirst(log.count - 2000) }
    }

    /// The scanner to use: USB, or the simulator (a slide, or a strip in the SA-21).
    private var connection: cs_connection {
        cs_connection(simulate: simulate ? 1 : 0, sim_frames: 1, sim_brightness: 1.6, sim_strip: simulateStrip ? 1 : 0,
                      sim_slide_feed: 0)
    }

    /// Runs `work` off the main thread with the UI marked busy. Does nothing while another job
    /// runs. Afterwards the files are listed again, and a check asked for meanwhile is done.
    private func run(_ title: String, _ work: @escaping (JobContext) -> Void) {
        guard !busy else { return }
        busy = true
        stage = title
        fraction = -1
        lastError = nil
        let ctx = JobContext(model: self)
        job = ctx
        append(Int32(CS_INFO), "— \(title) —")
        DispatchQueue.global(qos: .userInitiated).async {
            work(ctx)
            DispatchQueue.main.async {
                self.busy = false
                self.stage = ""
                self.job = nil
                self.refreshFiles()
                if self.checkWhenIdle {
                    self.checkWhenIdle = false
                    self.check()
                }
            }
        }
    }

    /// Asks the running job to stop: the engine sees it at its next progress call, a batch
    /// also between polls.
    func cancel() {
        job?.cancelled = true
        stage = "Stopping…"
    }

    // MARK: actions

    /// Look for the scanner once when the window first appears.
    func checkOnLaunch() {
        guard !launched else { return }
        launched = true
        check()
    }

    /// Asks the scanner what it is and what's in it, for Device Status and the menus.
    func check() {
        let conn = connection
        run("Check") { _ in
            var st = cs_status()
            let rc = withUnsafePointer(to: conn) { cs_check($0, &st) }
            DispatchQueue.main.async {
                if rc == CS_OK {
                    self.status = st
                    self.statusText = self.describe(st)
                } else {
                    self.status = nil
                    self.statusText = rc == CS_NOT_FOUND ? "Scanner not found." : "Couldn't connect to the scanner."
                    self.failed(rc, Self.string(st.error))
                }
            }
        }
    }

    func eject() { simple("Eject", cs_eject) }
    func load() { simple("Load", cs_load) }

    /// Runs an engine call that takes only the connection and an error buffer (eject, load).
    private func simple(_ title: String, _ f: @escaping (UnsafePointer<cs_connection>?, UnsafeMutablePointer<CChar>?, Int32) -> Int32) {
        let conn = connection
        run(title) { _ in
            var err = [CChar](repeating: 0, count: 512)
            let rc = withUnsafePointer(to: conn) { f($0, &err, 512) }
            DispatchQueue.main.async {
                // Film loaded or not? Checked when this job has ended: until then the app is busy
                // and check() does nothing. Not after a failure: a new job clears its alert.
                if rc == CS_OK { self.checkWhenIdle = true } else { self.failed(rc, String(cString: err)) }
            }
        }
    }

    func preview() { scan(preview: true) }

    /// Previews (and a strip's survey) are only for looking at, so they don't go in the scans
    /// folder, which holds only finished pictures (user's choice, 2026-12-13): they go to
    /// ~/Library/Caches/FrameForty/Previews, and each preview replaces the last.
    private static var previewFolder: URL {
        FileManager.default.urls(for: .cachesDirectory, in: .userDomainMask).first!
            .appendingPathComponent("FrameForty/Previews", isDirectory: true)
    }

    /// The path for the next preview, with the earlier previews deleted.
    private static func freshPreviewPath() throws -> String {
        let fm = FileManager.default
        let dir = previewFolder
        try fm.createDirectory(at: dir, withIntermediateDirectories: true)
        for name in (try? fm.contentsOfDirectory(atPath: dir.path)) ?? []
        where name.hasPrefix("preview") && name.hasSuffix(".png") {
            try? fm.removeItem(at: dir.appendingPathComponent(name))
        }
        return dir.appendingPathComponent("preview.png").path
    }

    /// The settings of a scan or preview, taken on the main thread for a job to use.
    struct ScanParams {
        var preview: Bool, dpi: Int, film: Int32, rotate: Int, dust: Bool, color: Bool, keepRaw: Bool
        var exposureEv: Double, slidesOnly = false
    }

    private func scanParams(preview: Bool) -> ScanParams {
        let filmCode: Int32 = film == .auto ? -1 : film == .negative ? 1 : 0
        return ScanParams(preview: preview, dpi: preview || step <= 1 ? 0 : maxDpi / step, film: preview && film == .auto ? 0 : filmCode,
                          rotate: rotate, dust: dust && !preview, color: color && !preview, keepRaw: keepRaw,
                          exposureEv: Double(exposureHalfStops) / 2)  // previews too, to see its effect
    }

    /// Runs one scan or preview through the engine (blocking: call it off the main thread).
    nonisolated private static func runScan(_ conn: cs_connection, _ p: ScanParams, to out: String,
                                            _ ctx: JobContext) -> (Int32, cs_scan_result) {
        var result = cs_scan_result()
        let rc: Int32 = out.withCString { path in
            var r = cs_scan_request(preview: p.preview ? 1 : 0, dpi: Int32(p.dpi), film: p.film,
                                    rotate: Int32(p.rotate), infrared: p.dust ? 1 : 0, autofocus: -1,
                                    color: p.color ? 1 : 0, dust: p.dust ? 1 : 0, proof: 0, frame: 0,
                                    strip_preview: 1, pictures: nil, keep_raw: p.keepRaw ? 1 : 0,
                                    exposure_ev: p.exposureEv, out_path: path, slides_only: p.slidesOnly ? 1 : 0)
            return withUnsafePointer(to: conn) { c in
                Self.withProgress(ctx) { cb, ptr in cs_scan(c, &r, cb, ptr, &result) }
            }
        }
        return (rc, result)
    }

    /// Scans (or previews) what's in the scanner with the current settings. A scan goes in the
    /// folder under the Name, or a dated name, made unique.
    func scan(preview: Bool = false) {
        let out: String
        do {
            out = try preview ? Self.freshPreviewPath()
                              : folder.appendingPathComponent(uniqueName(cleanName.isEmpty ? Self.defaultName() : cleanName) + ".tif").path
        } catch {
            showError(error.localizedDescription)
            return
        }
        let conn = connection
        let params = scanParams(preview: preview)
        run(preview ? "Preview" : "Scan") { ctx in
            let (rc, result) = Self.runScan(conn, params, to: out, ctx)
            self.finish(rc, result)
        }
    }

    // MARK: batch scanning

    /// Batch scanning is offered only when the last check found the slide mount
    /// adapter (it's checked again when it starts, on every poll and in every scan).
    var batchAvailable: Bool { status.map { Self.string($0.adapter_name) == "Mount" } ?? false }

    /// Scanner > Batch Scan Slides: on starts watching for slides, off stops.
    func setBatch(_ on: Bool) {
        if on { startBatch() } else if batch { cancel() }
    }

    /// Watches the scanner and scans each slide put in, with the settings as they are now,
    /// until stopped (Cancel or the menu item). Only with the slide mount adapter: it
    /// checks that before starting, on every poll and in every scan (the engine refuses a
    /// scan with any other adapter). A slide already in is scanned at once; after each scan
    /// the slide must be taken out before the next one counts, so none is scanned twice.
    func startBatch() {
        guard !busy, !batch, batchAvailable else { return }
        var conn = connection
        conn.sim_slide_feed = 1  // the simulator takes each slide out and puts the next one in
        var params = scanParams(preview: false)
        params.slidesOnly = true
        let folder = self.folder, name = cleanName
        batch = true
        batchCount = 0
        run("Batch Scan") { ctx in
            self.batchLoop(ctx, conn, params, folder: folder, name: name)
            DispatchQueue.main.async {
                self.append(Int32(CS_INFO), "Batch scanning stopped: \(self.batchCount) slide(s) scanned.")
                self.batch = false
            }
        }
    }

    /// The batch's job thread: checks the adapter, then polls the scanner about once a second
    /// (cs_media_check) and scans each slide put in, until cancelled or something fails.
    nonisolated private func batchLoop(_ ctx: JobContext, _ conn: cs_connection, _ params: ScanParams,
                                       folder: URL, name: String) {
        func onMain(_ f: @escaping @MainActor () -> Void) { DispatchQueue.main.async { f() } }
        func say(_ text: String) { onMain { if !ctx.cancelled { self.stage = text; self.fraction = -1 } } }
        func pause(_ seconds: Double) {
            let end = Date().addingTimeInterval(seconds)
            while !ctx.cancelled && Date() < end { Thread.sleep(forTimeInterval: 0.1) }
        }

        // The slide mount adapter, and nothing else, before anything is scanned.
        say("Checking the scanner")
        var st = cs_status()
        let rc = withUnsafePointer(to: conn) { cs_check($0, &st) }
        guard rc == CS_OK else {
            let err = Self.string(st.error)
            onMain { self.failed(rc, err) }
            return
        }
        let adapter = Self.string(st.adapter_name)
        guard adapter == "Mount" else {
            let has = adapter.isEmpty ? "no adapter" : "the \(Self.string(st.adapter))"
            onMain {
                self.status = st
                self.statusText = self.describe(st)
                let mount = self.mountAdapter
                self.showError("Batch scanning works only with the \(mount) slide mount adapter, and the scanner has "
                               + "\(has). Put in the \(mount), press Check, then turn on batch scanning again.",
                               title: "Batch Scanning Needs the Slide Adapter")
            }
            return
        }
        onMain {
            self.status = st
            self.statusText = self.describe(st)
        }

        cs_keep_awake(1)  // between scans too: a batch can wait a long time for the next slide
        defer { cs_keep_awake(0) }
        var waitForEmpty = false  // after a scan: the slide must come out before the next one
        var settled = true        // a slide already in is scanned at once; one put in, after a second
        while !ctx.cancelled {
            var m = cs_media()
            let mrc = withUnsafePointer(to: conn) { cs_media_check($0, &m) }
            if ctx.cancelled { break }
            guard mrc == CS_OK else {
                let err = Self.string(m.error)
                onMain { self.failed(mrc, err) }
                return
            }
            if m.film_loaded == 0 {
                waitForEmpty = false
                settled = false
                say("Waiting for a slide")
                pause(1)
                continue
            }
            if waitForEmpty {
                say("Take out the slide")
                pause(1)
                continue
            }
            if !settled {  // just put in: let it settle, and look again before scanning
                settled = true
                say("Slide in")
                pause(1)
                continue
            }
            // The poll's adapter name is a quick look; "" (unread) is left to the scan's own check.
            let now = Self.string(m.adapter_name)
            if !now.isEmpty && now != "Mount" {
                onMain {
                    self.showError("The slide mount adapter (\(self.mountAdapter)) was taken out, so batch scanning stopped.",
                                   title: "Batch Scanning Stopped")
                }
                return
            }
            let out = folder.appendingPathComponent(
                Self.uniqueName(name.isEmpty ? Self.defaultName() : name, in: folder) + ".tif").path
            say("Scanning")
            let (src, result) = Self.runScan(conn, params, to: out, ctx)
            if src == CS_OK {
                waitForEmpty = true
                let show = Self.string(result.show_path)
                onMain {
                    self.batchCount += 1
                    if !show.isEmpty { self.shown = URL(fileURLWithPath: show) }
                    self.refreshFiles()
                }
            } else if src == CS_CANCELLED {
                return
            } else if src == CS_NO_FILM {
                // taken out before the scan began: wait for it, or the next one
                onMain { self.append(Int32(CS_WARNING), "The slide was taken out before it was scanned.") }
            } else {
                let err = Self.string(result.error)
                onMain { self.failed(src, err) }
                return
            }
        }
    }

    /// Re-process a saved raw scan into NAME_final.tif (dust removal, negative conversion,
    /// colour correction), as `coolscan process` does.
    func processFile() {
        let p = NSOpenPanel()
        p.allowedContentTypes = [.tiff]
        p.directoryURL = folder
        p.message = "Choose a raw scan (not a _final, _ir or proof file)"
        p.prompt = "Process"
        guard p.runModal() == .OK, let url = p.url else { return }
        let name = url.deletingPathExtension().lastPathComponent
        if ["_final", "_ir", "_proof", "_mask"].contains(where: { name.hasSuffix($0) }) {
            lastError = "\(url.lastPathComponent) isn't a raw scan. Choose the scan itself (NAME.tif)."
            return
        }
        let filmCode: Int32 = film == .auto ? -1 : film == .negative ? 1 : 0
        let (dust, color) = (self.dust, self.color)
        run("Process \(url.lastPathComponent)") { ctx in
            var result = cs_scan_result()
            let rc: Int32 = url.path.withCString { path in
                var r = cs_process_request(input: path, dust: dust ? 1 : 0, color: color ? 1 : 0, film: filmCode, proof: 0)
                return Self.withProgress(ctx) { cb, ptr in cs_process(&r, cb, ptr, &result) }
            }
            self.finish(rc, result)
        }
    }

    /// Calls `body` with a C progress callback that reports to the UI and answers the cancel flag.
    nonisolated private static func withProgress(_ ctx: JobContext,
                                                 _ body: (cs_progress_fn, UnsafeMutableRawPointer) -> Int32) -> Int32 {
        let ptr = Unmanaged.passRetained(ctx).toOpaque()
        defer { Unmanaged<JobContext>.fromOpaque(ptr).release() }
        return body({ ctx, stage, fraction in
            guard let ctx = ctx else { return 1 }
            let job = Unmanaged<JobContext>.fromOpaque(ctx).takeUnretainedValue()
            let s = stage.map { String(cString: $0) } ?? ""
            DispatchQueue.main.async {
                guard let m = job.model, !job.cancelled else { return }
                m.stage = s
                m.fraction = fraction
            }
            return job.cancelled ? 0 : 1
        }, ptr)
    }

    /// A job's end: shows the picture it made, or the error (none when cancelled).
    nonisolated private func finish(_ rc: Int32, _ result: cs_scan_result) {
        let show = Self.string(result.show_path)
        let err = Self.string(result.error)
        DispatchQueue.main.async {
            if rc == CS_OK {
                if !show.isEmpty { self.shown = URL(fileURLWithPath: show) }
            } else if rc != CS_CANCELLED {
                self.failed(rc, err)
            }
        }
    }

    // MARK: files

    /// The Name setting with anything but letters, digits, - _ and . taken out.
    var cleanName: String {
        let allowed = CharacterSet.alphanumerics.union(CharacterSet(charactersIn: "-_."))
        return String(name.trimmingCharacters(in: .whitespaces).unicodeScalars.filter { allowed.contains($0) })
    }

    /// The name when none is given: scan_YYYYMMDD_HHMMSS.
    nonisolated private static func defaultName() -> String {
        let f = DateFormatter()
        f.dateFormat = "'scan_'yyyyMMdd_HHmmss"
        return f.string(from: Date())
    }

    /// `name`, or name-2, name-3 … so no earlier scan is overwritten (a scan's files are
    /// NAME.tif / .png, NAME_<n>.tif and NAME[_n]_final / _ir / _proof / _survey / _mask).
    func uniqueName(_ name: String) -> String { Self.uniqueName(name, in: folder) }

    nonisolated static func uniqueName(_ name: String, in folder: URL) -> String {
        let existing = (try? FileManager.default.contentsOfDirectory(atPath: folder.path)) ?? []
        func taken(_ n: String) -> Bool {
            let pattern = "^" + NSRegularExpression.escapedPattern(for: n) + "(\\.|_(\\d+|final|ir|proof|survey|mask)\\b)"
            guard let re = try? NSRegularExpression(pattern: pattern, options: .caseInsensitive) else { return false }
            return existing.contains { re.firstMatch(in: $0, range: NSRange($0.startIndex..., in: $0)) != nil }
        }
        if !taken(name) { return name }
        var k = 2
        while taken("\(name)-\(k)") { k += 1 }
        return "\(name)-\(k)"
    }

    /// Lists the folder's pictures again for the recent scans, newest first.
    func refreshFiles() {
        let fm = FileManager.default
        let urls = (try? fm.contentsOfDirectory(at: folder, includingPropertiesForKeys: [.contentModificationDateKey])) ?? []
        // Pictures worth showing: finished scans, previews and surveys; not the infrared or
        // mask files, and not a raw scan whose finished picture (NAME_final) is there too.
        let names = Set(urls.map { $0.deletingPathExtension().lastPathComponent })
        files = urls.filter { url in
            let ext = url.pathExtension.lowercased(), stem = url.deletingPathExtension().lastPathComponent
            guard ["png", "jpg", "tif", "tiff"].contains(ext) else { return false }
            if ["_ir", "_mask", "_proof"].contains(where: { stem.hasSuffix($0) }) { return false }
            return !names.contains(stem + "_final")
        }
            .sorted {
                let a = (try? $0.resourceValues(forKeys: [.contentModificationDateKey]).contentModificationDate) ?? .distantPast
                let b = (try? $1.resourceValues(forKeys: [.contentModificationDateKey]).contentModificationDate) ?? .distantPast
                return a > b
            }
    }

    // MARK: pictures

    private let imageCache = NSCache<NSString, NSImage>()

    /// The picture at `url`, scaled to at most `maxPixels` on its long side. Scans are large
    /// 16-bit TIFFs (70 MB at 2900 dpi, ~0.2 s to decode), so results are cached by file and
    /// modification date. (ImageIO's thumbnail call can't be used: it turns 16-bit greyscale
    /// TIFFs, the finished black-and-white negatives, almost white.)
    func image(_ url: URL, maxPixels: Int) -> NSImage? {
        let date = (try? url.resourceValues(forKeys: [.contentModificationDateKey]).contentModificationDate)?
            .timeIntervalSince1970 ?? 0
        let key = "\(url.path)|\(date)|\(maxPixels)" as NSString
        if let hit = imageCache.object(forKey: key) { return hit }
        let noCache = [kCGImageSourceShouldCache: false] as CFDictionary
        guard let src = CGImageSourceCreateWithURL(url as CFURL, noCache),
              let cg = CGImageSourceCreateImageAtIndex(src, 0, noCache) else { return nil }
        let scale = min(1, Double(maxPixels) / Double(max(cg.width, cg.height)))
        let w = max(1, Int((Double(cg.width) * scale).rounded())), h = max(1, Int((Double(cg.height) * scale).rounded()))
        guard let space = CGColorSpace(name: CGColorSpace.sRGB),
              let ctx = CGContext(data: nil, width: w, height: h, bitsPerComponent: 8, bytesPerRow: 0, space: space,
                                  bitmapInfo: CGImageAlphaInfo.noneSkipLast.rawValue) else { return nil }
        ctx.interpolationQuality = .high
        ctx.draw(cg, in: CGRect(x: 0, y: 0, width: w, height: h))
        guard let small = ctx.makeImage() else { return nil }
        let img = NSImage(cgImage: small, size: NSSize(width: w, height: h))
        imageCache.setObject(img, forKey: key)
        return img
    }

    /// Change… : picks the folder scans are saved in.
    func chooseFolder() {
        let p = NSOpenPanel()
        p.canChooseDirectories = true
        p.canChooseFiles = false
        p.canCreateDirectories = true
        p.directoryURL = folder
        p.prompt = "Use Folder"
        if p.runModal() == .OK, let u = p.url { folder = u }
    }

    // MARK: helpers

    /// Shows an alert.
    func showError(_ message: String, title: String = "Something went wrong") {
        errorTitle = title
        lastError = message
    }

    /// An engine call failed: a short message when there's simply no scanner on USB (the
    /// engine's full text is in the log), the engine's own message otherwise.
    func failed(_ rc: Int32, _ message: String) {
        if rc == CS_NOT_FOUND {
            statusText = "Scanner not found."
            status = nil
            showError("Connect the scanner, switch it on and wait about 30 seconds, then press Check.",
                      title: "Scanner Not Found")
        } else {
            // As the Windows and Linux apps: an error with no text still says something.
            showError(message.isEmpty ? "The scanner reported an error. The log has details." : message)
        }
    }

    /// One short line, e.g. "LS-40 ED · SA-21 strip · film loaded"; firmware and focus go
    /// to the log.
    private func describe(_ s: cs_status) -> String {
        let scanner = Self.string(s.scanner).replacingOccurrences(of: "Nikon ", with: "")
        append(1, "\(Self.string(s.scanner)), firmware \(Self.string(s.firmware)); \(Self.string(s.adapter))"
            + (s.focus >= 0 ? "; focus \(s.focus)" : ""))
        var adapter: String
        switch Self.string(s.adapter_name) {
        case "Mount": adapter = "\(Self.mountAdapter(Self.string(s.scanner))) slides"
        case "6Strip": adapter = "SA-21 strip"
        case "": adapter = "no adapter"
        default: adapter = Self.string(s.adapter)
        }
        return [scanner, adapter, s.film_loaded != 0 ? "film loaded" : "no film"].joined(separator: " · ")
    }

    // MARK: development aid

    /// For measuring the status bar (COOLSCAN_MEASURE_STATUS): the state of a batch, as if running.
    func showBatchStatusForMeasuring(count: Int, stage: String, fraction: Double) {
        batch = true
        batchCount = count
        busy = true
        self.stage = stage
        self.fraction = fraction
    }

    /// A string from one of the C structs' char arrays, which Swift imports as tuples.
    nonisolated static func string<T>(_ tuple: T) -> String {
        withUnsafeBytes(of: tuple) { raw in
            let bytes = raw.bindMemory(to: CChar.self)
            return String(cString: bytes.baseAddress!)
        }
    }
}
