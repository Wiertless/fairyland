import Security
import Spikes
import SwiftUI
import UniformTypeIdentifiers

@main
struct FairySpikesApp: App {
    init() {
        spike_log_init(logURL.path, sink)
        // `xtool launch <bundle-id> -- --run S3C,S1,S2,S2M` runs spikes without taps (needs a mounted DDI).
        // Or Documents/autorun.txt (pushed over USB with afcclient): run once on open, then deleted.
        var args = CommandLine.arguments
        let autorun = documents.appendingPathComponent("autorun.txt")
        if let list = try? String(contentsOf: autorun, encoding: .utf8) {
            try? FileManager.default.removeItem(at: autorun)
            args += ["--run", list.trimmingCharacters(in: .whitespacesAndNewlines)]
        }
        if let i = args.firstIndex(of: "--run"), i + 1 < args.count {
            let ids: [String: spike_id] = ["S1": SPIKE_S1, "S2": SPIKE_S2, "S2M": SPIKE_S2M,
                                           "S3A": SPIKE_S3A, "S3B": SPIKE_S3B, "S3C": SPIKE_S3C]
            let todo = args[i + 1].uppercased().split(separator: ",").compactMap { ids[String($0)] }
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.5) {
                spike_note("auto-run: \(args[i + 1])")
                let identity = loadIdentity() ?? bundledIdentity()
                for id in todo { run(id, identity: identity) }
            }
        }
    }
    var body: some Scene { WindowGroup { ContentView() } }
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

let documents = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
let logURL = documents.appendingPathComponent("spike.log")
let workDir: URL = {
    let d = FileManager.default.temporaryDirectory.appendingPathComponent("spike", isDirectory: true)
    try? FileManager.default.createDirectory(at: d, withIntermediateDirectories: true)
    return d
}()

// MARK: signing identity (imported from SideStore's exported .p12, kept in this app's keychain)

private let identityLabel = "fairyland.spike.identity"

func loadIdentity() -> SecIdentity? {
    let q: [String: Any] = [kSecClass as String: kSecClassIdentity, kSecAttrLabel as String: identityLabel,
                            kSecReturnRef as String: true]
    var out: CFTypeRef?
    guard SecItemCopyMatching(q as CFDictionary, &out) == errSecSuccess, let out else { return nil }
    return (out as! SecIdentity)
}

func importP12(_ data: Data, password: String) throws -> SecIdentity {
    var items: CFArray?
    let st = SecPKCS12Import(data as CFData, [kSecImportExportPassphrase as String: password] as CFDictionary, &items)
    guard st == errSecSuccess, let arr = items as? [[String: Any]], let first = arr.first,
          let idAny = first[kSecImportItemIdentity as String] else {
        throw NSError(domain: "p12", code: Int(st), userInfo: [NSLocalizedDescriptionKey: "SecPKCS12Import failed: \(st)"])
    }
    let identity = idAny as! SecIdentity
    SecItemDelete([kSecClass as String: kSecClassIdentity, kSecAttrLabel as String: identityLabel] as CFDictionary)
    let add = SecItemAdd([kSecValueRef as String: identity, kSecAttrLabel as String: identityLabel] as CFDictionary, nil)
    if add != errSecSuccess { spike_note("warning: keychain store failed (\(add)); import again after relaunch") }
    return identity
}

/// The xtool dev identity bundled by make_p12.sh (same team as this app), imported on first use.
func bundledIdentity() -> SecIdentity? {
    guard let url = Bundle.module.url(forResource: "dev", withExtension: "p12", subdirectory: "Resources"),
          let data = try? Data(contentsOf: url) else { return nil }
    do { return try importP12(data, password: "fairyland") }
    catch { spike_note("bundled dev.p12 import failed: \(error.localizedDescription)"); return nil }
}

func der(_ c: SecCertificate) -> Data { SecCertificateCopyData(c) as Data }

/// Leaf + intermediate + root, picking Apple CA certs by issuer/subject match.
func certChain(_ identity: SecIdentity) -> [Data] {
    var leaf: SecCertificate?
    SecIdentityCopyCertificate(identity, &leaf)
    guard let leaf else { return [] }
    let cas = appleCACerts.values.compactMap { SecCertificateCreateWithData(nil, Data(base64Encoded: $0)! as CFData) }
    var chain = [leaf]
    while chain.count < 3, let last = chain.last,
          let issuer = SecCertificateCopyNormalizedIssuerSequence(last) as Data?,
          issuer != SecCertificateCopyNormalizedSubjectSequence(last) as Data?,
          let next = cas.first(where: { SecCertificateCopyNormalizedSubjectSequence($0) as Data? == issuer }) {
        chain.append(next)
    }
    return chain.map(der)
}

private let signCallback: spike_sign_fn = { ctx, msg, n, sig, siglen in
    let key = Unmanaged<SecKey>.fromOpaque(ctx!).takeUnretainedValue()
    var err: Unmanaged<CFError>?
    guard let s = SecKeyCreateSignature(key, .rsaSignatureMessagePKCS1v15SHA256,
                                        Data(bytes: msg!, count: n) as CFData, &err) as Data?,
          s.count <= siglen!.pointee else { return -1 }
    s.copyBytes(to: sig!, count: s.count)
    siglen!.pointee = s.count
    return 0
}

/// Runs a spike with a C signer built from the identity (nil identity is fine for S3*).
func run(_ id: spike_id, identity: SecIdentity?) {
    var signer = spike_signer()
    var keepAlive: [Data] = []
    var key: SecKey?
    if let identity {
        SecIdentityCopyPrivateKey(identity, &key)
        keepAlive = certChain(identity)
        spike_note("signing chain: \(keepAlive.count) cert(s)")
    }
    keepAlive.withUnsafeBufferPointersOrEmpty { ptrs in
        signer.sign = signCallback
        signer.ctx = key.map { Unmanaged.passUnretained($0).toOpaque() }
        signer.ncerts = Int32(ptrs.count)
        withUnsafeMutableBytes(of: &signer.certs) { raw in
            let c = raw.bindMemory(to: UnsafePointer<UInt8>?.self)
            for (i, p) in ptrs.enumerated() { c[i] = p.baseAddress }
        }
        withUnsafeMutableBytes(of: &signer.cert_len) { raw in
            let c = raw.bindMemory(to: Int.self)
            for (i, p) in ptrs.enumerated() { c[i] = p.count }
        }
        spike_run(id, &signer, workDir.path)
    }
}

extension Array where Element == Data {
    /// Gives stable byte pointers for every element for the duration of `body`.
    func withUnsafeBufferPointersOrEmpty(_ body: ([UnsafeBufferPointer<UInt8>]) -> Void) {
        func go(_ i: Int, _ acc: [UnsafeBufferPointer<UInt8>]) {
            if i == count { body(acc); return }
            self[i].withUnsafeBytes { go(i + 1, acc + [$0.bindMemory(to: UInt8.self)]) }
        }
        go(0, [])
    }
}

// MARK: UI

struct ContentView: View {
    @ObservedObject var log = LogModel.shared
    @State private var identity: SecIdentity? = loadIdentity() ?? bundledIdentity()
    @State private var importing = false
    @State private var p12: Data?
    @State private var password = ""
    @State private var previous = (try? String(contentsOf: logURL, encoding: .utf8)) ?? ""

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
                Section("Spikes (a crash = result too: reopen the app, the log is kept)") {
                    Button("S3a  x18 preserved?") { run(SPIKE_S3A, identity: nil) }
                    Button("S3b  TPIDR_EL0 writable/preserved?") { run(SPIKE_S3B, identity: nil) }
                    Button("S3c  TSD slot via tpidrro_el0") { run(SPIKE_S3C, identity: nil) }
                    Button("S1   sign Mach-O + dlopen") { run(SPIKE_S1, identity: identity) }.disabled(identity == nil)
                    Button("S2   signed ELF + mmap") { run(SPIKE_S2, identity: identity) }.disabled(identity == nil)
                    Button("S2'  signed Mach-O + our mmap") { run(SPIKE_S2M, identity: identity) }.disabled(identity == nil)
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
            .fileImporter(isPresented: $importing, allowedContentTypes: [.pkcs12, .data]) { result in
                guard case .success(let url) = result else { return }
                let ok = url.startAccessingSecurityScopedResource()
                defer { if ok { url.stopAccessingSecurityScopedResource() } }
                p12 = try? Data(contentsOf: url)
            }
        }
    }
}
