import Foundation
import Security
import SpikeKit
import Spikes
import SwiftUI
import UniformTypeIdentifiers

@main
struct FairySpikesApp: App {
    init() {
        spike_log_init(logURL.path, sink)
        UIApplication.shared.isIdleTimerDisabled = true  // keep the iPad awake while spikes run hands-free
        // `xtool launch <bundle-id> -- --run S3C,S1,S2,S2M` runs spikes without taps (needs a mounted DDI).
        // Or Documents/autorun.txt (pushed over USB with afcclient): run once on open, then deleted.
        var args = CommandLine.arguments
        let autorun = documents.appendingPathComponent("autorun.txt")
        if let list = try? String(contentsOf: autorun, encoding: .utf8) {
            try? FileManager.default.removeItem(at: autorun)
            args += ["--run", list.trimmingCharacters(in: .whitespacesAndNewlines)]
        }
        // "KEEP" in the list: as the switch "keep running in the background"
        let keep = args.firstIndex(of: "--run").map { $0 + 1 < args.count && args[$0 + 1].uppercased().contains("KEEP") } ?? false
        if keep || UserDefaults.standard.bool(forKey: "keepRunning") { spike_keep_running(1) }
        // "TERM" in the list opens the terminal; Documents/termscript.txt (if present) is typed into it after 3 s.
        if let i = args.firstIndex(of: "--run"), i + 1 < args.count, args[i + 1].uppercased().contains("TERM") {
            let script = documents.appendingPathComponent("termscript.txt")
            let text = (try? String(contentsOf: script, encoding: .utf8)) ?? ""
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.3) {
                spike_note("auto-run: TERM")
                AppState.shared.terminal = true
                if !text.isEmpty {
                    DispatchQueue.main.asyncAfter(deadline: .now() + 3) {
                        for (n, line) in text.split(separator: "\n", omittingEmptySubsequences: false).enumerated() {
                            DispatchQueue.main.asyncAfter(deadline: .now() + 0.4 * Double(n)) {
                                TermController.shared.type(line.replacingOccurrences(of: "^C", with: "\u{3}")
                                    .replacingOccurrences(of: "^D", with: "\u{4}")
                                    .replacingOccurrences(of: "^[", with: "\u{1b}") + "\r")
                            }
                        }
                    }
                }
            }
        } else if let i = args.firstIndex(of: "--run"), i + 1 < args.count {
            let ids: [String: spike_id] = ["S1": SPIKE_S1, "S2": SPIKE_S2, "S2M": SPIKE_S2M,
                                           "S3A": SPIKE_S3A, "S3B": SPIKE_S3B, "S3C": SPIKE_S3C,
                                           "S5": SPIKE_S5, "S6": SPIKE_S6, "S7": SPIKE_S7, "S9": SPIKE_S9, "S4": SPIKE_S4, "M2": SPIKE_M2, "BENCH": SPIKE_BENCH, "TXM": SPIKE_TXM, "S11": SPIKE_S11, "JIT": SPIKE_JIT]
            let todo = args[i + 1].uppercased().split(separator: ",").compactMap { ids[String($0)] }
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.5) {
                spike_note("auto-run: \(args[i + 1])")
                let identity = loadIdentity() ?? bundledIdentity()
                // M2/S11 start extension processes, which needs the main queue free (S11 also blocks for a debugger)
                let onThread: Set<UInt32> = [SPIKE_M2.rawValue, SPIKE_BENCH.rawValue, SPIKE_S11.rawValue, SPIKE_JIT.rawValue]
                let main = todo.filter { !onThread.contains($0.rawValue) }, bg = todo.filter { onThread.contains($0.rawValue) }
                for id in main { run(id, identity: identity) }
                if !bg.isEmpty { Thread { for id in bg { run(id, identity: identity) } }.start() }
            }
        }
    }
    @Environment(\.scenePhase) private var phase
    var body: some Scene {
        WindowGroup { ContentView() }
            // set again on every activation: the value set in init(), before any scene exists, doesn't stick
            .onChange(of: phase) { _, p in if p == .active { UIApplication.shared.isIdleTimerDisabled = true } }
    }
}

@MainActor final class AppState: ObservableObject {
    static let shared = AppState()
    @Published var terminal = false
}

// C log sink -> UI. Lines also go to Documents/spike.log (written and fsync'd on the C side).
@MainActor final class LogModel: ObservableObject {
    static let shared = LogModel()
    @Published var lines: [String] = []
}

private let sink: spike_sink_fn = { cLine in
    guard let cLine else { return }
    let line = String(cString: cLine)
    DispatchQueue.main.async { LogModel.shared.lines.append(line) }
}


// MARK: UI

struct ContentView: View {
    @ObservedObject var log = LogModel.shared
    @ObservedObject var state = AppState.shared
    @State private var identity: SecIdentity? = loadIdentity() ?? bundledIdentity()
    @AppStorage("keepRunning") private var keepRunning = false
    @State private var importing = false
    @State private var p12: Data?
    @State private var password = ""
    // Only the log's tail: strace runs grow spike.log past 80 MiB, and one Text of all of it got the app
    // jetsam-killed at launch (2.5 GiB resident).
    @State private var previous: String = {
        guard let h = try? FileHandle(forReadingFrom: logURL) else { return "" }
        defer { try? h.close() }
        let end = (try? h.seekToEnd()) ?? 0
        try? h.seek(toOffset: end > 32768 ? end - 32768 : 0)
        return String(decoding: (try? h.readToEnd()) ?? Data(), as: UTF8.self)
    }()

    var body: some View {
        NavigationStack {
            List {
                Section("Signing certificate (bundled dev.p12, or import one)") {
                    Text(identity == nil ? "No certificate imported" : "Certificate imported ✓")
                    Button("Import .p12…") { importing = true }
                    if p12 != nil {
                        SecureField(".p12 password (may be empty)", text: $password)
                        Button("Use this certificate") {
                            do { identity = try importP12(p12!, password: password); spike_note("certificate imported") }
                            catch { spike_note("import failed: \(error.localizedDescription)") }
                            p12 = nil; password = ""
                        }
                    }
                }
                Section("Linux") {
                    Button("Terminal (Alpine sh on lxk)") { state.terminal = true }.disabled(identity == nil)
                    Toggle("Keep running in the background (uses battery)", isOn: $keepRunning)
                        .onChange(of: keepRunning) { _, on in spike_keep_running(on ? 1 : 0) }
                }
                Section("Spikes (a crash = result too: reopen the app, the log is kept)") {
                    Button("S3a  x18 preserved?") { run(SPIKE_S3A, identity: nil) }
                    Button("S3b  TPIDR_EL0 writable/preserved?") { run(SPIKE_S3B, identity: nil) }
                    Button("S3c  TSD slot via tpidrro_el0") { run(SPIKE_S3C, identity: nil) }
                    Button("S1   sign Mach-O + dlopen") { run(SPIKE_S1, identity: identity) }.disabled(identity == nil)
                    Button("S2   signed ELF + mmap") { run(SPIKE_S2, identity: identity) }.disabled(identity == nil)
                    Button("S2'  signed Mach-O + our mmap") { run(SPIKE_S2M, identity: identity) }.disabled(identity == nil)
                    Button("S5   16 extension processes (~25 s)") { run(SPIKE_S5, identity: nil) }
                    Button("S6   Metal in extension -> host layer (~15 s)") { run(SPIKE_S6, identity: nil) }
                    Button("S9   ANGLE GLES3 triangle (~12 s)") { run(SPIKE_S9, identity: nil) }
                    Button("S7   memory limit") { run(SPIKE_S7, identity: nil) }
                    Button("S4   converted busybox, signed on device") { run(SPIKE_S4, identity: identity) }.disabled(identity == nil)
                    Button("S11  JIT: waits 90 s for spikes/jit/jitbroker.py") { Thread { run(SPIKE_S11, identity: nil) }.start() }
                    Button("M2   lxk: Alpine busybox commands") { let i = identity; Thread { run(SPIKE_M2, identity: i) }.start() }.disabled(identity == nil)
                }
                Section("Log (also in Files → On My iPad → FairySpikes → spike.log)") {
                    ForEach(Array(log.lines.enumerated()), id: \.offset) { Text($0.element).font(.system(.caption, design: .monospaced)) }
                    Button("Clear log file") { try? "".write(to: logURL, atomically: false, encoding: .utf8); log.lines = []; previous = "" }
                }
                if !previous.isEmpty {
                    Section("Previous runs (from spike.log)") {
                        Text(previous).font(.system(.caption2, design: .monospaced)).textSelection(.enabled)
                    }
                }
            }
            .navigationTitle("Fairyland spikes")
            .fullScreenCover(isPresented: $state.terminal) { TerminalScreen(identity: identity, shown: $state.terminal) }
            .fileImporter(isPresented: $importing, allowedContentTypes: [.pkcs12, .data]) { result in
                guard case .success(let url) = result else { return }
                let ok = url.startAccessingSecurityScopedResource()
                defer { if ok { url.stopAccessingSecurityScopedResource() } }
                p12 = try? Data(contentsOf: url)
            }
        }
    }
}
