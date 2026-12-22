// S5/S6 extension side. Each NSExtension request from the host starts one of these processes
// (XPCService._MultipleInstances in Support/S5-Info.plist).
import Foundation
import SpikeKit
import Spikes
import os

/// A guest process (lxk fork/exec child): job from the app over the auxiliary connection, then lxk until it exits.
private func lxChild(_ job: Int, _ info: [AnyHashable: Any], _ context: NSExtensionContext) {
    var stale = false
    let lib = (info["lib"] as? Data).flatMap { try? URL(resolvingBookmarkData: $0, bookmarkDataIsStale: &stale) }
    _ = lib?.startAccessingSecurityScopedResource()
    let docs = (info["docs"] as? Data).flatMap { try? URL(resolvingBookmarkData: $0, bookmarkDataIsStale: &stale) }
    _ = docs?.startAccessingSecurityScopedResource()
    spike_log_init((docs?.path ?? (info["docsPath"] as? String ?? "")) + "/spike.log", nil)
    let libPath = lib.map { $0.deletingLastPathComponent().path } ?? (info["libPath"] as? String ?? "")  // bookmark = Library/fairyland
    let ctx = Unmanaged.passUnretained(context).toOpaque()
    DispatchQueue.global().async {
        // One guest process per job; when lxk can reset this process after one, it waits as a spare for the next
        // (no new process launch for the app's next fork).
        var job = Int32(job), runs = 0
        while true {
            let r = spike_lxchild_prepare(ctx, job, libPath)
            if r != 0 {
                if r != -7 { spike_note("[lxproc pid \(getpid())] job \(job): fetch failed \(r) (lib \(lib != nil))") }
                break
            }
            guard let app = info["appExecutable"] as? String else { break }
            app.withCString { p in
                spike_ents_source = p  // code signed here must carry the app's entitlements + identifier (S5)
                run(SPIKE_LXCHILD, identity: loadIdentity() ?? bundledIdentity())
            }
            runs += 1
            // every reuse leaves the last guest's code ranges dead in the arena: a bound keeps it from filling
            let rc = runs >= 32 ? -9 : spike_lxchild_recycle()
            if rc != 0 { break }
            job = -2
        }
        context.completeRequest(returningItems: nil)
        DispatchQueue.global().asyncAfter(deadline: .now() + 0.5) { exit(0) }
    }
}

@objc(S5Handler) final class S5Handler: NSObject, NSExtensionRequestHandling {
    func beginRequest(with context: NSExtensionContext) {
        let info = (context.inputItems.first as? NSExtensionItem)?.userInfo ?? [:]
        if let job = info["lxjob"] as? Int { lxChild(job, info, context); return }
        let idx = info["idx"] as? Int ?? -1
        let s6 = info["s6"] as? Bool ?? false
        let s9 = info["s9"] as? Bool ?? false
        let s11 = info["s11"] as? Bool ?? false
        var stale = false
        let docsURL = (info["docs"] as? Data).flatMap { try? URL(resolvingBookmarkData: $0, bookmarkDataIsStale: &stale) }
        let access = docsURL?.startAccessingSecurityScopedResource() ?? false
        let docs = docsURL?.path ?? (info["docsPath"] as? String ?? "")
        spike_log_init(docs + "/spike.log", nil)  // append to the host's log
        spike_note("[ext \(idx) pid \(getpid())] started; bookmark resolved=\(docsURL != nil) access=\(access)"
                   + " available=\(os_proc_available_memory() >> 20) MiB")
        // Return at once: runs 13-15 blocked this thread and the auxiliary XPC connection never delivered.
        if s11 {  // waits up to 90 s for the broker, then runs; complete only afterwards
            Thread { spike_s11(1); context.completeRequest(returningItems: nil) }.start()
            return
        }
        DispatchQueue.global().async {
            if s9 {
                spike_s9_ext(Int32(idx))
                DispatchQueue.main.sync { spike_s9_ext(Int32(idx)) }
            } else if s6 {
                spike_s5_ext_aux(Int32(idx), Unmanaged.passUnretained(context).toOpaque(), 1)
            } else {
                spike_s5_ext(Int32(idx), docs)
                spike_s5_ext_aux(Int32(idx), Unmanaged.passUnretained(context).toOpaque(), 0)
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
            }
            DispatchQueue.global().asyncAfter(deadline: .now() + 20) { context.completeRequest(returningItems: nil) }
        }
    }
}
