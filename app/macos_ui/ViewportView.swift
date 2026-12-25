import MacXBridge
import SwiftUI

/// Hosts the layer that swap chains present to, and takes the guest's keyboard and mouse input.
struct ViewportView: NSViewRepresentable {
    let emulator: MXEmulator
    let isGuestPresenting: Bool

    final class Coordinator {
        var wasPresenting = false
    }

    func makeCoordinator() -> Coordinator {
        Coordinator()
    }

    func makeNSView(context: Context) -> MXViewportView {
        MXViewportView(emulator: emulator)
    }

    func updateNSView(_ view: MXViewportView, context: Context) {
        // A program that shows its first frame gets the keyboard, without a click.
        if isGuestPresenting && !context.coordinator.wasPresenting {
            view.window?.makeFirstResponder(view)
        }
        context.coordinator.wasPresenting = isGuestPresenting
    }
}
