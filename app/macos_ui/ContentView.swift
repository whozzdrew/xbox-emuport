import MacXBridge
import SwiftUI
import UniformTypeIdentifiers

struct ContentView: View {
    @ObservedObject var model: EmulatorModel
    @AppStorage("showsConsole") private var showsConsole = true
    @AppStorage("showsRegisters") private var showsRegisters = true

    var body: some View {
        VStack(spacing: 0) {
            VSplitView {
                HSplitView {
                    ViewportView(emulator: model.emulator,
                                 isGuestPresenting: model.isGuestPresenting)
                        .overlay { viewportMessage }
                        .frame(minWidth: 320, maxWidth: .infinity, minHeight: 180,
                               maxHeight: .infinity)
                    if showsRegisters {
                        RegistersView(model: model)
                            .frame(minWidth: 230, idealWidth: 250, maxWidth: 320)
                    }
                }
                if showsConsole {
                    ConsoleView(model: model)
                        .frame(minHeight: 120, idealHeight: 240, maxHeight: .infinity)
                }
            }
            Divider()
            statusBar
        }
        .frame(minWidth: 720, minHeight: 480)
        .toolbar { toolbar }
        .fileImporter(isPresented: $model.isChoosingFile, allowedContentTypes: [.exe]) {
            model.load($0)
        }
        .alert("MacX", isPresented: showsError) {
            Button("OK") {}
        } message: {
            Text(model.errorMessage ?? "")
        }
    }

    private var showsError: Binding<Bool> {
        Binding(
            get: { model.errorMessage != nil },
            set: { if !$0 { model.errorMessage = nil } })
    }

    @ViewBuilder private var viewportMessage: some View {
        if !model.isRenderingTestScene && !model.isGuestPresenting {
            Text(model.state == .empty
                ? "Load a homebrew PE32+ executable to begin"
                : "No graphics output: the program has no swap chain")
                .foregroundStyle(.secondary)
                .frame(maxWidth: .infinity, maxHeight: .infinity)
                .background(.black) // Covers the last frame of a program that ended.
                .allowsHitTesting(false) // Windows without a swap chain take clicks too.
        }
    }

    private var statusBar: some View {
        HStack {
            Text(model.status.isEmpty ? "Nothing loaded" : model.status)
                .lineLimit(1)
                .truncationMode(.middle)
                .help(model.status)
            Spacer()
            Text("\(model.instructionCount) instructions")
                .monospacedDigit()
        }
        .font(.callout)
        .foregroundStyle(.secondary)
        .padding(.horizontal, 10)
        .padding(.vertical, 5)
    }

    @ToolbarContentBuilder private var toolbar: some ToolbarContent {
        ToolbarItemGroup {
            Button { model.isChoosingFile = true } label: {
                Label("Load", systemImage: "folder")
            }
            Button { model.canPause ? model.pause() : model.run() } label: {
                Label(model.canPause ? "Pause" : "Run",
                      systemImage: model.canPause ? "pause.fill" : "play.fill")
            }
            .disabled(!model.canRun && !model.canPause)
            Button { model.step() } label: {
                Label("Step", systemImage: "arrow.right.to.line")
            }
            .disabled(!model.canRun)
            Button { model.reset() } label: {
                Label("Reset", systemImage: "arrow.counterclockwise")
            }
            .disabled(!model.canReset)
        }
        ToolbarItemGroup {
            Toggle(isOn: $showsConsole) {
                Label("Console", systemImage: "rectangle.bottomthird.inset.filled")
            }
            Toggle(isOn: $showsRegisters) {
                Label("Registers", systemImage: "sidebar.right")
            }
        }
    }
}
