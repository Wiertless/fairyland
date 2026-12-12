// S5 extension side. Each NSExtension request from the host starts (or reuses) one of these processes.
import Foundation
import os
import SpikeKit
import Spikes

@objc(S5Handler) final class S5Handler: NSObject, NSExtensionRequestHandling {
    func beginRequest(with context: NSExtensionContext) {
        let info = (context.inputItems.first as? NSExtensionItem)?.userInfo ?? [:]
        let idx = info["idx"] as? Int ?? -1
        var stale = false
        let docsURL = (info["docs"] as? Data).flatMap { try? URL(resolvingBookmarkData: $0, bookmarkDataIsStale: &stale) }
        let access = docsURL?.startAccessingSecurityScopedResource() ?? false
        let docs = docsURL?.path ?? (info["docsPath"] as? String ?? "")
        spike_log_init(docs + "/spike.log", nil)  // append to the host's log
        spike_note("[ext \(idx) pid \(getpid())] started; bookmark resolved=\(docsURL != nil) access=\(access)"
                   + " available=\(os_proc_available_memory() >> 20) MiB")
        // Run on the calling thread and keep it busy, like LiveContainer's handler (it never returns). Run 9: a
        // handler that returned at once had all 16 requests served by one process.
        spike_note("[ext \(idx)] beginRequest on main thread: \(Thread.isMainThread)")
        spike_s5_ext(Int32(idx), docs)
        spike_s5_ext_aux(Int32(idx), Unmanaged.passUnretained(context).toOpaque())
        let ep = info["endpoint"] as AnyObject?
        spike_s5_ext_xpc(Int32(idx), ep.map { Unmanaged.passUnretained($0).toOpaque() })
        if idx == 0 {
            let identity = loadIdentity() ?? bundledIdentity()
            spike_note("[ext 0] S2' inside the extension, extension's own entitlements:")
            run(SPIKE_S2M, identity: identity)
            if let app = info["appExecutable"] as? String {
                spike_note("[ext 0] S2' inside the extension, host app's entitlements + identifier:")
                app.withCString { p in
                    spike_ents_source = p
                    run(SPIKE_S2M, identity: identity)
                    spike_ents_source = nil
                }
            }
        }
        Thread.sleep(forTimeInterval: 20)
        context.completeRequest(returningItems: nil)
    }
}
