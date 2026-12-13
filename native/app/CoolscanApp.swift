// SPDX-License-Identifier: GPL-2.0-only
// Coolscan for macOS: a native SwiftUI front end for the C++ engine.
import AppKit
import SwiftUI

@main
struct CoolscanApp: App {
    @StateObject private var model = ScannerModel()

    var body: some Scene {
        WindowGroup("Coolscan") {
            ContentView()
                .environmentObject(model)
                .frame(minWidth: 900, minHeight: 600)
        }
        .commands {
            CommandGroup(replacing: .newItem) {}
            CommandMenu("Scanner") {
                Button("Check") { model.check() }.keyboardShortcut("k").disabled(model.busy)
                Button("Preview") { model.preview() }.keyboardShortcut("p").disabled(model.busy)
                Button("Scan") { model.scan() }.keyboardShortcut("s").disabled(model.busy)
                Divider()
                Button("Process a Saved Scan…") { model.processFile() }.keyboardShortcut("o").disabled(model.busy)
                Divider()
                Button("Load Film") { model.load() }.disabled(model.busy)
                Button("Eject Film") { model.eject() }.keyboardShortcut("e").disabled(model.busy)
                Divider()
                Button("Cancel") { model.cancel() }.keyboardShortcut(".").disabled(!model.busy)
                Divider()
                Toggle("Use Simulated Scanner", isOn: $model.simulate)
                Toggle("Simulated Strip Adapter (SA-21)", isOn: $model.simulateStrip).disabled(!model.simulate)
            }
        }
    }
}

struct ContentView: View {
    @EnvironmentObject var model: ScannerModel

    var body: some View {
        NavigationSplitView {
            Sidebar()
                .navigationSplitViewColumnWidth(min: 260, ideal: 290, max: 360)
        } detail: {
            VStack(spacing: 0) {
                Viewer()
                Thumbnails()
                Divider()
                StatusBar()
                if model.showLog { LogView().frame(height: 150) }
            }
        }
        .alert("Something went wrong", isPresented: Binding(get: { model.lastError != nil },
                                                            set: { if !$0 { model.lastError = nil } })) {
            Button("OK", role: .cancel) {}
        } message: {
            Text(model.lastError ?? "")
        }
    }
}

struct Sidebar: View {
    @EnvironmentObject var model: ScannerModel

    var body: some View {
        Form {
            Section("Scanner") {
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
            Section("Film") {
                Picker("Film", selection: $model.film) {
                    ForEach(FilmChoice.allCases) { Text($0.rawValue).tag($0) }
                }
                .pickerStyle(.segmented)
                .labelsHidden()
            }
            Section("Scan") {
                Picker("Resolution", selection: $model.dpi) {
                    Text("2900 dpi (full)").tag(0)
                    ForEach(model.dpis.dropFirst(), id: \.self) { Text("\($0) dpi").tag($0) }
                }
                Picker("Rotate", selection: $model.rotate) {
                    Text("None").tag(0)
                    Text("90° right").tag(90)
                    Text("180°").tag(180)
                    Text("90° left").tag(270)
                }
                Toggle("Remove dust and scratches", isOn: $model.dust)
                Toggle("Colour correction", isOn: $model.color)
                TextField("Name", text: $model.name, prompt: Text("automatic"))
            }
            Section {
                HStack {
                    Button("Preview") { model.preview() }
                    Spacer()
                    Button("Scan") { model.scan() }
                        .keyboardShortcut(.defaultAction)
                        .buttonStyle(.borderedProminent)
                }
                .disabled(model.busy)
                Button("Process a Saved Scan…") { model.processFile() }.disabled(model.busy)
            }
            Section("Saved in") {
                HStack {
                    Text(model.folder.path)
                        .font(.caption)
                        .lineLimit(2)
                        .truncationMode(.middle)
                    Spacer()
                    Button("Change…") { model.chooseFolder() }.disabled(model.busy)
                }
                Button("Show in Finder") { NSWorkspace.shared.activateFileViewerSelecting([model.shown ?? model.folder]) }
            }
            Section {
                Text("Each scan is saved as NAME.tif (the raw scan, kept for the archive) and, with dust removal or colour correction, NAME_final.tif. Negatives are detected and converted. With the SA-21 strip adapter, Preview shows the whole strip with its pictures found, and Scan scans every picture whole (NAME_1.tif, NAME_2.tif …), joining the parts that lie in neighbouring windows.")
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }
        }
        .formStyle(.grouped)
    }
}

struct Viewer: View {
    @EnvironmentObject var model: ScannerModel

    var body: some View {
        ZStack {
            Color(nsColor: .underPageBackgroundColor)
            if let url = model.shown, let img = NSImage(contentsOf: url) {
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

struct Thumbnails: View {
    @EnvironmentObject var model: ScannerModel

    var body: some View {
        if !model.files.isEmpty {
            ScrollView(.horizontal) {
                LazyHStack(spacing: 8) {
                    ForEach(model.files.prefix(60), id: \.self) { url in
                        Button { model.shown = url } label: {
                            VStack(spacing: 2) {
                                if let img = NSImage(contentsOf: url) {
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

struct StatusBar: View {
    @EnvironmentObject var model: ScannerModel

    var body: some View {
        HStack(spacing: 10) {
            if model.busy {
                if model.fraction >= 0 {
                    ProgressView(value: model.fraction).frame(width: 160)
                    Text("\(model.stage) \(Int(model.fraction * 100))%").monospacedDigit()
                } else {
                    ProgressView().controlSize(.small)
                    Text(model.stage)
                }
                Button("Cancel") { model.cancel() }
            } else {
                Text("Ready").foregroundStyle(.secondary)
            }
            Spacer()
            Toggle("Log", isOn: $model.showLog).toggleStyle(.button).controlSize(.small)
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 6)
    }
}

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
