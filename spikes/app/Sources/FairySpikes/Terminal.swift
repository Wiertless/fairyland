// Terminal screen: SwiftTerm view <-> lxk tty (line discipline in runtime/lxk/tty.c). The guest shell runs on a
// background thread (run(SPIKE_TERM) never returns); a reader thread moves guest output into the view.
import Security
import SpikeKit
import Spikes
import SwiftTerm
import SwiftUI
import UIKit

final class TermController: NSObject, TerminalViewDelegate {
    static let shared = TermController()
    let view = TerminalView(frame: CGRect(x: 0, y: 0, width: 800, height: 600))
    private var started = false

    func start(identity: SecIdentity?) {
        guard !started else { return }
        started = true
        view.terminalDelegate = self
        view.font = UIFont.monospacedSystemFont(ofSize: 14, weight: .regular)
        // SwiftTerm's iOS default background is .clear, and draw() "clears" dirty cells by filling with it: a
        // transparent fill erases nothing, so overwritten text (\r progress lines, redraws) piled up on screen.
        view.nativeBackgroundColor = .black
        view.nativeForegroundColor = UIColor(white: 0.9, alpha: 1)
        let ui = spike_term_open()
        let reader = Thread {
            var inb = [CChar](repeating: 0, count: 16384)
            var outb = [CChar](repeating: 0, count: 32768)
            while true {
                let k = read(ui, &inb, inb.count)
                if k <= 0 { break }
                let o = inb.withUnsafeBufferPointer { i in
                    outb.withUnsafeMutableBufferPointer { op in spike_term_output(i.baseAddress, k, op.baseAddress, op.count) }
                }
                let chunk = outb[0..<o].map { UInt8(bitPattern: $0) }
                DispatchQueue.main.async { self.view.feed(byteArray: chunk[...]) }
            }
        }
        reader.start()
        let shell = Thread { run(SPIKE_TERM, identity: identity) }
        shell.stackSize = 1 << 20
        shell.start()
        let t = view.getTerminal()
        spike_term_resize(Int32(t.rows), Int32(t.cols))
    }

    /// Types `text` as if from the keyboard (hands-free tests: Documents/termscript.txt).
    func type(_ text: String) {
        let b = Array(text.utf8)
        b.withUnsafeBufferPointer { p in
            p.baseAddress!.withMemoryRebound(to: CChar.self, capacity: p.count) { spike_term_input($0, p.count) }
        }
    }

    func send(source: TerminalView, data: ArraySlice<UInt8>) {
        data.withUnsafeBufferPointer { p in
            guard let base = p.baseAddress else { return }
            base.withMemoryRebound(to: CChar.self, capacity: p.count) { spike_term_input($0, p.count) }
        }
    }
    func sizeChanged(source: TerminalView, newCols: Int, newRows: Int) { spike_term_resize(Int32(newRows), Int32(newCols)) }
    func setTerminalTitle(source: TerminalView, title: String) {}
    func hostCurrentDirectoryUpdate(source: TerminalView, directory: String?) {}
    func scrolled(source: TerminalView, position: Double) {}
    func requestOpenLink(source: TerminalView, link: String, params: [String: String]) {}
    func bell(source: TerminalView) {}
    func clipboardCopy(source: TerminalView, content: Data) { UIPasteboard.general.string = String(data: content, encoding: .utf8) }
    func iTermContent(source: TerminalView, content: ArraySlice<UInt8>) {}
    func rangeChanged(source: TerminalView, startY: Int, endY: Int) {}
}

struct TerminalHost: UIViewRepresentable {
    func makeUIView(context: Context) -> TerminalView {
        let v = TermController.shared.view
        DispatchQueue.main.async { _ = v.becomeFirstResponder() }
        return v
    }
    func updateUIView(_ v: TerminalView, context: Context) {}
}

struct TerminalScreen: View {
    let identity: SecIdentity?
    @Binding var shown: Bool
    var body: some View {
        ZStack(alignment: .topTrailing) {
            TerminalHost().ignoresSafeArea(.container, edges: .bottom)
            Button("Close") { shown = false }.padding(8).buttonStyle(.borderedProminent)
        }
        .background(Color.black)
        .onAppear { TermController.shared.start(identity: identity) }
    }
}
