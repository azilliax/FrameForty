// SPDX-License-Identifier: GPL-2.0-only
// The app's state and the jobs it runs through the engine's C interface (capi.h).
import AppKit
import Foundation
import ImageIO

enum FilmChoice: String, CaseIterable, Identifiable {
    case auto = "Auto", slide = "Slide", negative = "Negative"
    var id: String { rawValue }
}

struct LogLine: Identifiable {
    let id = UUID()
    let level: Int32
    let text: String
}

/// Shared with the C callbacks: the cancel flag and where progress goes.
final class JobContext: @unchecked Sendable {
    weak var model: ScannerModel?
    var cancelled = false
    init(model: ScannerModel) { self.model = model }
}

@MainActor
final class ScannerModel: ObservableObject {
    // settings (kept between launches)
    @Published var folder: URL { didSet { UserDefaults.standard.set(folder.path, forKey: "folder"); refreshFiles() } }
    @Published var name = ""
    @Published var film: FilmChoice = .auto
    @Published var dpi = 0                  // 0 = full resolution
    @Published var rotate = 0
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
    @Published var busy = false
    @Published var stage = ""
    @Published var fraction: Double = -1
    @Published var status: cs_status?
    @Published var statusText = "Press Check to find the scanner."
    @Published var log: [LogLine] = []
    @Published var shown: URL?
    @Published var files: [URL] = []
    @Published var lastError: String?
    @Published var errorTitle = "Something went wrong"
    @Published var showLog = false          // hidden at launch
    @Published var showThumbnails = false   // the strip of recent scans, hidden at launch
    private var launched = false

    private var job: JobContext?
    let dpis = [2900, 1450, 967, 725, 580, 483, 414, 362, 322, 290]

    init() {
        let saved = UserDefaults.standard.string(forKey: "folder")
        let pictures = FileManager.default.urls(for: .picturesDirectory, in: .userDomainMask).first!
        folder = saved.map { URL(fileURLWithPath: $0) } ?? pictures.appendingPathComponent("FrameForty")
        try? FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
        installLogCallback()
        refreshFiles()
    }

    // MARK: engine plumbing

    private func installLogCallback() {
        let ctx = Unmanaged.passUnretained(self).toOpaque()
        cs_set_log_callback({ ctx, level, msg in
            guard let ctx = ctx, let msg = msg else { return }
            let model = Unmanaged<ScannerModel>.fromOpaque(ctx).takeUnretainedValue()
            let text = String(cString: msg)
            DispatchQueue.main.async { model.append(level, text) }
        }, ctx)
    }

    private func append(_ level: Int32, _ text: String) {
        log.append(LogLine(level: level, text: text))
        if log.count > 2000 { log.removeFirst(log.count - 2000) }
    }

    private var connection: cs_connection {
        cs_connection(simulate: simulate ? 1 : 0, sim_frames: 1, sim_brightness: 1.6, sim_strip: simulateStrip ? 1 : 0)
    }

    /// Runs `work` off the main thread with the UI marked busy.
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
            }
        }
    }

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

    private func simple(_ title: String, _ f: @escaping (UnsafePointer<cs_connection>?, UnsafeMutablePointer<CChar>?, Int32) -> Int32) {
        let conn = connection
        run(title) { _ in
            var err = [CChar](repeating: 0, count: 512)
            let rc = withUnsafePointer(to: conn) { f($0, &err, 512) }
            DispatchQueue.main.async {
                if rc != CS_OK { self.failed(rc, String(cString: err)) }
                self.check()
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

    func scan(preview: Bool = false) {
        let out: String
        do {
            out = try preview ? Self.freshPreviewPath()
                              : folder.appendingPathComponent(uniqueName(cleanName.isEmpty ? defaultName() : cleanName) + ".tif").path
        } catch {
            showError(error.localizedDescription)
            return
        }
        let conn = connection
        let filmCode: Int32 = film == .auto ? -1 : film == .negative ? 1 : 0
        let req = (preview: preview, dpi: preview ? 0 : dpi, film: preview && film == .auto ? 0 : filmCode,
                   rotate: rotate, dust: dust && !preview, color: color && !preview, keepRaw: keepRaw,
                   exposureEv: Double(exposureHalfStops) / 2)  // previews too, to see its effect
        run(preview ? "Preview" : "Scan") { ctx in
            var result = cs_scan_result()
            let rc: Int32 = out.withCString { path in
                var r = cs_scan_request(preview: req.preview ? 1 : 0, dpi: Int32(req.dpi), film: req.film,
                                        rotate: Int32(req.rotate), infrared: req.dust ? 1 : 0, autofocus: -1,
                                        color: req.color ? 1 : 0, dust: req.dust ? 1 : 0, proof: 0, frame: 0,
                                        strip_preview: 1, pictures: nil, keep_raw: req.keepRaw ? 1 : 0,
                                        exposure_ev: req.exposureEv, out_path: path)
                return withUnsafePointer(to: conn) { c in
                    Self.withProgress(ctx) { cb, ptr in cs_scan(c, &r, cb, ptr, &result) }
                }
            }
            self.finish(rc, result)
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

    var cleanName: String {
        let allowed = CharacterSet.alphanumerics.union(CharacterSet(charactersIn: "-_."))
        return String(name.trimmingCharacters(in: .whitespaces).unicodeScalars.filter { allowed.contains($0) })
    }

    private func defaultName() -> String {
        let f = DateFormatter()
        f.dateFormat = "'scan_'yyyyMMdd_HHmmss"
        return f.string(from: Date())
    }

    /// `name`, or name-2, name-3 … so no earlier scan is overwritten (a scan's files are
    /// NAME.tif / .png, NAME_<n>.tif and NAME[_n]_final / _ir / _proof / _survey / _mask).
    func uniqueName(_ name: String) -> String {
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
            showError(message)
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
        case "Mount": adapter = "MA-20 slides"
        case "6Strip": adapter = "SA-21 strip"
        case "": adapter = "no adapter"
        default: adapter = Self.string(s.adapter)
        }
        return [scanner, adapter, s.film_loaded != 0 ? "film loaded" : "no film"].joined(separator: " · ")
    }

    nonisolated static func string<T>(_ tuple: T) -> String {
        withUnsafeBytes(of: tuple) { raw in
            let bytes = raw.bindMemory(to: CChar.self)
            return String(cString: bytes.baseAddress!)
        }
    }
}
