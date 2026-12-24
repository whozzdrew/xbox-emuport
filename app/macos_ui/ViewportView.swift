import MacXBridge
import MetalKit
import QuartzCore
import SwiftUI

/// Hosts the CAMetalLayer that swap chains present to. The emulator draws from its own thread, so
/// the MTKView's draw loop stays off; the view only keeps the drawable sized to the window.
struct ViewportView: NSViewRepresentable {
    let model: EmulatorModel

    func makeNSView(context: Context) -> MTKView {
        let view = MTKView(frame: .zero, device: model.emulator.metalDevice)
        view.isPaused = true
        view.enableSetNeedsDisplay = false
        view.autoResizeDrawable = true
        view.colorPixelFormat = .bgra8Unorm
        view.layer?.backgroundColor = .black
        model.emulator.viewportLayer = view.layer as? CAMetalLayer
        return view
    }

    func updateNSView(_ view: MTKView, context: Context) {}
}
