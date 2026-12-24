import SwiftUI

@main
struct MacXApp: App {
    @StateObject private var model = EmulatorModel()

    var body: some Scene {
        Window("MacX", id: "main") {
            ContentView(model: model)
        }
        .defaultSize(width: 1200, height: 800)
        .commands {
            CommandGroup(replacing: .newItem) {
                Button("Load Homebrew PE32+ (.exe)…") { model.isChoosingFile = true }
                    .keyboardShortcut("o")
            }
            CommandMenu("Emulation") {
                Button("Run") { model.run() }
                    .keyboardShortcut("r")
                    .disabled(!model.canRun)
                Button("Pause") { model.pause() }
                    .keyboardShortcut(".")
                    .disabled(!model.canPause)
                Button("Step Instruction") { model.step() }
                    .keyboardShortcut("'")
                    .disabled(!model.canRun)
                Divider()
                Button("Reset") { model.reset() }
                    .keyboardShortcut("r", modifiers: [.command, .shift])
                    .disabled(!model.canReset)
            }
            CommandMenu("Debug") {
                Toggle("Trace CPU Instructions", isOn: $model.tracesCpu)
                Toggle("Log GPU Commands", isOn: $model.logsGpuCommands)
                Divider()
                Toggle("Graphics Self-Test", isOn: Binding(
                    get: { model.isRenderingTestScene },
                    set: { model.setTestScene($0) }))
                Button("Audio Self-Test") { model.playTestTone() }
            }
        }
    }
}
