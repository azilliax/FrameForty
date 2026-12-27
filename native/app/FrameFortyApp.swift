// SPDX-License-Identifier: GPL-2.0-only
// FrameForty for macOS: a native SwiftUI front end for the C++ engine.
import AppKit
import SwiftUI

/// The app: one main window, the Help window, and the menu bar's Scanner menu. One
/// ScannerModel holds all the state and is shared with every view.
@main
struct FrameFortyApp: App {
    @StateObject private var model = ScannerModel()

    var body: some Scene {
        WindowGroup("FrameForty") {
            ContentView()
                .environmentObject(model)
                // the sidebar's settings fit without scrolling, and the status bar fits on one line
                // in a batch with a 10-digit count (1090 pt measured: COOLSCAN_MEASURE_STATUS)
                .frame(minWidth: 1100, minHeight: 630)
        }
        .commands {
            CommandGroup(replacing: .newItem) {}
            CommandGroup(replacing: .appInfo) {
                Button("About FrameForty") { AppText.showAbout() }
            }
            CommandGroup(replacing: .help) { HelpMenuItem() }
            CommandGroup(after: .toolbar) {
                Toggle("Show Recent Scans", isOn: $model.showThumbnails).keyboardShortcut("r", modifiers: [.command, .option])
                Toggle("Show Log", isOn: $model.showLog).keyboardShortcut("l", modifiers: [.command, .option])
                Divider()
            }
            CommandMenu("Scanner") {
                Button("Check") { model.check() }.keyboardShortcut("k").disabled(model.busy)
                Button("Preview") { model.preview() }.keyboardShortcut("p").disabled(model.busy)
                Button("Scan") { model.scan() }.keyboardShortcut("s").disabled(model.busy)
                Toggle("Batch Scan Slides", isOn: Binding(get: { model.batch }, set: { model.setBatch($0) }))
                    .keyboardShortcut("b").disabled(!model.batch && (model.busy || !model.batchAvailable))
                Divider()
                Button("Process a Saved Scan…") { model.processFile() }.keyboardShortcut("o").disabled(model.busy)
                Toggle("Also Keep Raw Scans", isOn: $model.keepRaw).disabled(model.batch)
                Divider()
                Button("Load Film") { model.load() }.disabled(model.busy)
                Button("Eject Film") { model.eject() }.keyboardShortcut("e").disabled(model.busy)
                Divider()
                Button("Cancel") { model.cancel() }.keyboardShortcut(".").disabled(!model.busy)
                Divider()
                Toggle("Use Simulated Scanner", isOn: $model.simulate).disabled(model.batch)
                Toggle("Simulated Strip Adapter (SA-21)", isOn: $model.simulateStrip).disabled(!model.simulate || model.batch)
            }
        }

        Window("FrameForty Help", id: "help") {
            TextFileView(name: "Help")
        }
        .defaultSize(width: 620, height: 680)
    }
}

/// The About panel and Help window show text files from the app bundle (app/Resources),
/// so their wording can be changed without touching the code.
enum AppText {
    /// The text of `name`.txt from the bundle, or a line saying it's missing.
    static func load(_ name: String) -> String {
        guard let url = Bundle.main.url(forResource: name, withExtension: "txt"),
              let text = try? String(contentsOf: url, encoding: .utf8) else {
            return "\(name).txt is missing from the app bundle."
        }
        return text.trimmingCharacters(in: .whitespacesAndNewlines)
    }

    /// Short lines standing alone after a blank line (no final full stop) are headings: bold.
    static func styled(_ text: String) -> AttributedString {
        var out = AttributedString()
        let lines = text.components(separatedBy: "\n")
        for (i, line) in lines.enumerated() {
            var part = AttributedString(line + (i + 1 < lines.count ? "\n" : ""))
            let heading = (i == 0 || lines[i - 1].isEmpty) && !line.isEmpty && line.count < 40
                && !line.hasPrefix("-") && !".:;".contains(line.last!)
            if heading { part.font = .system(i == 0 ? .title3 : .headline).bold() }
            out += part
        }
        return out
    }

    static func showAbout() {
        let style = NSMutableParagraphStyle()
        style.alignment = .center
        // Label colour, so the text follows light and dark mode (plain text would stay black).
        let credits = NSAttributedString(string: load("About"), attributes: [
            .font: NSFont.systemFont(ofSize: NSFont.smallSystemFontSize),
            .foregroundColor: NSColor.labelColor,
            .paragraphStyle: style,
        ])
        NSApp.orderFrontStandardAboutPanel(options: [.credits: credits])
        NSApp.activate(ignoringOtherApps: true)
    }
}

/// Help > FrameForty Help: opens the Help window (through the environment's openWindow).
struct HelpMenuItem: View {
    @Environment(\.openWindow) private var openWindow
    var body: some View {
        Button("FrameForty Help") { openWindow(id: "help") }.keyboardShortcut("?", modifiers: .command)
    }
}

/// A bundled text file (Help), scrollable and selectable, with its headings in bold.
struct TextFileView: View {
    let name: String
    var body: some View {
        ScrollView {
            Text(AppText.styled(AppText.load(name)))
                .font(.body)
                .lineSpacing(3)
                .textSelection(.enabled)
                .frame(maxWidth: .infinity, alignment: .leading)
                .padding(24)
        }
        .background(Color(nsColor: .textBackgroundColor))
    }
}

/// The main window: the settings sidebar on the left; the picture, recent scans, status bar
/// and log on the right. Checks for the scanner when it first appears.
struct ContentView: View {
    @EnvironmentObject var model: ScannerModel

    var body: some View {
        // A fixed sidebar: the settings are always visible (no button to collapse them).
        HStack(spacing: 0) {
            Sidebar().frame(width: 290)
            Divider()
            VStack(spacing: 0) {
                Viewer()
                if model.showThumbnails { Thumbnails() }
                Divider()
                StatusBar()
                if model.showLog { LogView().frame(height: 150) }
            }
        }
        .onAppear {
            model.checkOnLaunch()
            Snapshot.scheduleIfRequested(model)
        }
        .alert(model.errorTitle, isPresented: Binding(get: { model.lastError != nil },
                                                            set: { if !$0 { model.lastError = nil } })) {
            Button("OK", role: .cancel) {}
        } message: {
            Text(model.lastError ?? "")
        }
    }
}

/// Device Status, the scan settings, the folder scans are saved in, and Preview and Scan.
struct Sidebar: View {
    @EnvironmentObject var model: ScannerModel

    var body: some View {
        // The settings scroll; Preview and Scan stay pinned at the bottom of the pane.
        VStack(spacing: 0) {
            settings
            Divider()
            HStack {
                Button("Preview") { model.preview() }
                Spacer()
                Button("Scan") { model.scan() }
                    .keyboardShortcut(.defaultAction)
                    .buttonStyle(.borderedProminent)
            }
            .controlSize(.large)
            .disabled(model.busy)
            .padding(.horizontal, 20)
            .padding(.vertical, 12)
        }
    }

    private var settings: some View {
        Form {
            Section("Device Status") {
                Text(model.statusText)
                    .font(.callout)
                    .foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
                HStack {
                    Button("Check") { model.check() }
                    Button("Load") { model.load() }
                    Button("Eject") { model.eject() }
                }
                .disabled(model.busy)
                if model.simulate {
                    Label("Simulated scanner", systemImage: "testtube.2").foregroundStyle(.orange)
                }
            }
            Section("Scan") {
                Picker("Film", selection: $model.film) {
                    ForEach(FilmChoice.allCases) { Text($0.rawValue).tag($0) }
                }
                .pickerStyle(.segmented)
                .labelsHidden()
                .help("Film type: Auto detects slides and colour or black-and-white negatives")
                Picker("Resolution", selection: $model.step) {
                    ForEach(1...10, id: \.self) { n in
                        // verbatim: as before, "2900 dpi", not a localised "2,900 dpi"
                        Text(verbatim: n == 1 ? "\(model.maxDpi) dpi (full)" : "\(model.maxDpi / n) dpi").tag(n)
                    }
                }
                Picker("Rotate", selection: $model.rotate) {
                    Text("None").tag(0)
                    Text("90° right").tag(90)
                    Text("180°").tag(180)
                    Text("90° left").tag(270)
                }
                Toggle("Remove dust and scratches", isOn: $model.dust)
                Toggle("Colour correction", isOn: $model.color)
                Picker("Exposure", selection: $model.exposureHalfStops) {
                    ForEach(ScannerModel.exposures, id: \.halfStops) { Text($0.label).tag($0.halfStops) }
                }
                .help("Auto meters each picture so its highlights don't clip. Brighter or darker adjusts that exposure; brighter can clip highlights.")
                TextField("Name", text: $model.name, prompt: Text("automatic"))
            }
            .disabled(model.batch)  // a batch scans every slide with the settings it started with
            Section {
                Text((model.folder.path as NSString).abbreviatingWithTildeInPath)
                    .font(.callout)
                    .lineLimit(1)
                    .truncationMode(.middle)
                    .help(model.folder.path)
            } header: {
                HStack {
                    Text("Saved in")
                    Spacer()
                    Button("Change…") { model.chooseFolder() }.disabled(model.busy)
                    Button {
                        // the shown picture if it's one of the scans (a preview lives elsewhere), else the folder
                        var target = model.folder
                        if let s = model.shown,
                           s.deletingLastPathComponent().standardizedFileURL == model.folder.standardizedFileURL {
                            target = s
                        }
                        NSWorkspace.shared.activateFileViewerSelecting([target])
                    } label: {
                        Image(systemName: "folder")
                    }
                    .help("Show in Finder")
                    .accessibilityLabel("Show in Finder")
                }
                .controlSize(.small)
            }
        }
        .formStyle(.grouped)
    }
}

/// The picture last scanned, previewed or picked from the recent scans, fitted to the space.
struct Viewer: View {
    @EnvironmentObject var model: ScannerModel

    var body: some View {
        ZStack {
            Color(nsColor: .underPageBackgroundColor)
            if let url = model.shown, let img = model.image(url, maxPixels: 2400) {
                Image(nsImage: img)
                    .resizable()
                    .interpolation(.high)
                    .aspectRatio(contentMode: .fit)
                    .padding(12)
                    .overlay(alignment: .bottomLeading) {
                        Text(url.lastPathComponent)
                            .font(.caption)
                            .padding(.horizontal, 8).padding(.vertical, 3)
                            .background(.thinMaterial, in: RoundedRectangle(cornerRadius: 5))
                            .padding(18)
                    }
            } else {
                VStack(spacing: 8) {
                    Image(systemName: "film").font(.system(size: 44)).foregroundStyle(.secondary)
                    Text("Load a slide or strip, then press Preview or Scan.").foregroundStyle(.secondary)
                }
            }
        }
    }
}

/// The strip of recent scans in the folder (newest first, at most 60); a click shows one.
struct Thumbnails: View {
    @EnvironmentObject var model: ScannerModel

    var body: some View {
        if !model.files.isEmpty {
            ScrollView(.horizontal) {
                LazyHStack(spacing: 8) {
                    ForEach(model.files.prefix(60), id: \.self) { url in
                        Button { model.shown = url } label: {
                            VStack(spacing: 2) {
                                if let img = model.image(url, maxPixels: 160) {
                                    Image(nsImage: img).resizable().aspectRatio(contentMode: .fit).frame(height: 54)
                                }
                                Text(url.deletingPathExtension().lastPathComponent)
                                    .font(.system(size: 9)).lineLimit(1).frame(width: 96)
                            }
                            .padding(3)
                            .background(RoundedRectangle(cornerRadius: 4)
                                .stroke(model.shown == url ? Color.accentColor : .clear, lineWidth: 2))
                        }
                        .buttonStyle(.plain)
                    }
                }
                .padding(8)
            }
            .frame(height: 86)
            .background(.bar)
        }
    }
}

/// The job's stage and progress with Cancel (Stop Batch in a batch), the batch count, and
/// the switches for the recent scans and the log.
struct StatusBar: View {
    @EnvironmentObject var model: ScannerModel

    var body: some View {
        HStack(spacing: 10) {
            if model.batch {
                Label("Batch · \(model.batchCount) scanned", systemImage: "square.stack.3d.up")
                    .foregroundStyle(Color.accentColor)
                    .monospacedDigit()
                    .lineLimit(1)
                    .fixedSize()
            }
            if model.busy {
                if model.fraction >= 0 {
                    ProgressView(value: model.fraction).frame(width: 160)
                    Text("\(model.stage) \(Int(model.fraction * 100))%").monospacedDigit().lineLimit(1).fixedSize()
                } else {
                    ProgressView().controlSize(.small)
                    Text(model.stage).lineLimit(1).fixedSize()
                }
                Button(model.batch ? "Stop Batch" : "Cancel") { model.cancel() }.fixedSize()
            } else {
                Text("Ready").foregroundStyle(.secondary)
            }
            Spacer()
            Toggle(isOn: $model.showThumbnails) { Label("Recent", systemImage: "photo.on.rectangle") }
                .toggleStyle(.button).controlSize(.small).help("Show the recent scans")
            Toggle(isOn: $model.showLog) { Label("Log", systemImage: "text.alignleft") }
                .toggleStyle(.button).controlSize(.small).help("Show the log")
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 6)
    }
}

/// The engine's log, coloured by level, kept scrolled to the newest line.
struct LogView: View {
    @EnvironmentObject var model: ScannerModel

    var body: some View {
        ScrollViewReader { proxy in
            ScrollView {
                LazyVStack(alignment: .leading, spacing: 1) {
                    ForEach(model.log) { line in
                        Text(line.text)
                            .font(.system(size: 11, design: .monospaced))
                            .foregroundStyle(line.level >= Int32(CS_ERROR_LEVEL) ? Color.red
                                             : line.level == Int32(CS_WARNING) ? Color.orange : Color.primary)
                            .textSelection(.enabled)
                            .id(line.id)
                    }
                }
                .padding(8)
                .frame(maxWidth: .infinity, alignment: .leading)
            }
            .background(Color(nsColor: .textBackgroundColor))
            .onChange(of: model.log.count) { _ in
                if let last = model.log.last { proxy.scrollTo(last.id, anchor: .bottom) }
            }
        }
    }
}

/// Development aid: with COOLSCAN_SNAPSHOT=/path/file.png in the environment, the app draws
/// a window into that PNG a few seconds after launch and quits, to check the layout without
/// screen-recording permission. COOLSCAN_SNAPSHOT_APPEARANCE = dark / light;
/// COOLSCAN_SNAPSHOT_WINDOW = help or about (default: the main window);
/// COOLSCAN_SNAPSHOT_HEIGHT sets the main window's height (default 860 pt).
enum Snapshot {
    /// COOLSCAN_SNAPSHOT_BATCH=1 also turns on batch scanning after the launch check, and
    /// COOLSCAN_SNAPSHOT_DELAY sets the seconds before the picture (default 5).
    @MainActor static func scheduleIfRequested(_ model: ScannerModel) {
        let env = ProcessInfo.processInfo.environment
        if env["COOLSCAN_MEASURE_STATUS"] != nil { return measureStatusBar(model) }
        guard let path = env["COOLSCAN_SNAPSHOT"] else { return }
        if let a = env["COOLSCAN_SNAPSHOT_APPEARANCE"] {
            NSApp.appearance = NSAppearance(named: a == "dark" ? .darkAqua : .aqua)
        }
        let want = env["COOLSCAN_SNAPSHOT_WINDOW"] ?? "main"
        DispatchQueue.main.asyncAfter(deadline: .now() + 3) {
            if let main = NSApp.windows.first(where: { $0.title == "FrameForty" }) {
                var f = main.frame
                f.size = NSSize(width: 1100, height: 860)
                if let h = env["COOLSCAN_SNAPSHOT_HEIGHT"].flatMap(Double.init) { f.size.height = h }
                main.setFrame(f, display: true)
            }
            if want == "about" { AppText.showAbout() }
            if want == "help", let item = NSApp.mainMenu?.items.last?.submenu?.items.first(where: { $0.title == "FrameForty Help" }),
               let menu = item.menu {
                menu.performActionForItem(at: menu.index(of: item))
            }
        }
        if env["COOLSCAN_SNAPSHOT_BATCH"] == "1" {
            DispatchQueue.main.asyncAfter(deadline: .now() + 3.5) { model.startBatch() }
        }
        let delay = env["COOLSCAN_SNAPSHOT_DELAY"].flatMap(Double.init) ?? 5
        DispatchQueue.main.asyncAfter(deadline: .now() + delay) {
            let window = NSApp.windows.first { w in
                guard w.isVisible else { return false }
                switch want {
                case "help": return w.title == "FrameForty Help"
                case "about": return w is NSPanel
                default: return w.title == "FrameForty"
                }
            }
            if let view = window?.contentView?.superview ?? window?.contentView,
               let rep = view.bitmapImageRepForCachingDisplay(in: view.bounds) {
                view.cacheDisplay(in: view.bounds, to: rep)
                try? rep.representation(using: .png, properties: [:])?.write(to: URL(fileURLWithPath: path))
            }
            NSApp.terminate(nil)
        }
    }

    /// COOLSCAN_MEASURE_STATUS=1: print the width the status bar needs on one line in the
    /// widest states of a batch (a 10-digit count), then quit.
    @MainActor static func measureStatusBar(_ model: ScannerModel) {
        DispatchQueue.main.asyncAfter(deadline: .now() + 3) {
            let cases: [(String, Double)] = [("Scanning", 1.0), ("Removing dust and scratches", -1),
                                             ("Checking the scanner", -1), ("Waiting for a slide", -1)]
            for (stage, fraction) in cases {
                model.showBatchStatusForMeasuring(count: 9_999_999_999, stage: stage, fraction: fraction)
                let view = NSHostingView(rootView: StatusBar().environmentObject(model).fixedSize())
                print(String(format: "status bar %@ %@: %.1f pt", stage, fraction >= 0 ? "100%" : "", view.fittingSize.width))
            }
            fflush(stdout)
            // With COOLSCAN_SNAPSHOT too: the widest state, in a window at its minimum width.
            guard let path = ProcessInfo.processInfo.environment["COOLSCAN_SNAPSHOT"],
                  let main = NSApp.windows.first(where: { $0.title == "FrameForty" }) else { exit(0) }
            model.showBatchStatusForMeasuring(count: 9_999_999_999, stage: "Scanning", fraction: 1.0)
            main.setContentSize(NSSize(width: 100, height: 700))  // clamped to the minimum
            DispatchQueue.main.asyncAfter(deadline: .now() + 1) {
                print(String(format: "window content width: %.0f pt", main.contentView?.bounds.width ?? 0))
                if let view = main.contentView?.superview ?? main.contentView,
                   let rep = view.bitmapImageRepForCachingDisplay(in: view.bounds) {
                    view.cacheDisplay(in: view.bounds, to: rep)
                    try? rep.representation(using: .png, properties: [:])?.write(to: URL(fileURLWithPath: path))
                }
                fflush(stdout)
                exit(0)
            }
        }
    }
}
