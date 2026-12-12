// Shared by the app and the S5 extension: signing identity (xtool dev .p12 bundled here) and the spike runner.
import Foundation
import Security
import Spikes

public let documents = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
public let logURL = documents.appendingPathComponent("spike.log")
public let workDir: URL = {
    let d = FileManager.default.temporaryDirectory.appendingPathComponent("spike", isDirectory: true)
    try? FileManager.default.createDirectory(at: d, withIntermediateDirectories: true)
    return d
}()

// MARK: signing identity (bundled xtool dev .p12 or an imported one, kept in this process's keychain)

private let identityLabel = "fairyland.spike.identity"

public func loadIdentity() -> SecIdentity? {
    let q: [String: Any] = [kSecClass as String: kSecClassIdentity, kSecAttrLabel as String: identityLabel,
                            kSecReturnRef as String: true]
    var out: CFTypeRef?
    guard SecItemCopyMatching(q as CFDictionary, &out) == errSecSuccess, let out else { return nil }
    return (out as! SecIdentity)
}

public func importP12(_ data: Data, password: String) throws -> SecIdentity {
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
public func bundledIdentity() -> SecIdentity? {
    guard let url = Bundle.module.url(forResource: "dev", withExtension: "p12", subdirectory: "Resources"),
          let data = try? Data(contentsOf: url) else { return nil }
    do { return try importP12(data, password: "fairyland") }
    catch { spike_note("bundled dev.p12 import failed: \(error.localizedDescription)"); return nil }
}

func der(_ c: SecCertificate) -> Data { SecCertificateCopyData(c) as Data }

/// Leaf + intermediate + root, picking Apple CA certs by issuer/subject match.
public func certChain(_ identity: SecIdentity) -> [Data] {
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
public func run(_ id: spike_id, identity: SecIdentity?) {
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
