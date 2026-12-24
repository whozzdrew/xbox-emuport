import MacXBridge
import SwiftUI

struct Register: Identifiable {
    let id: String
    let value: UInt64
    /// Differs from the previous stop, as a debugger would highlight.
    let changed: Bool
}

struct ConsoleLine: Identifiable {
    let id: UInt64
    let channel: MXLogChannel
    let level: MXLogLevel
    let text: String
}

/// Main-thread view state for the emulator, refreshed by polling.
@MainActor
final class EmulatorModel: ObservableObject {
    static let maximumLines = 2000
    private static let registerNames = [
        "RAX", "RCX", "RDX", "RBX", "RSP", "RBP", "RSI", "RDI",
        "R8", "R9", "R10", "R11", "R12", "R13", "R14", "R15",
    ]

    let emulator = MXEmulator()

    @Published private(set) var state = MXRunState.empty
    @Published private(set) var status = ""
    @Published private(set) var nextInstruction = ""
    @Published private(set) var instructionCount: UInt64 = 0
    @Published private(set) var registers: [Register] = []
    @Published private(set) var lines: [ConsoleLine] = []
    @Published private(set) var isRenderingTestScene = false
    @Published private(set) var isGuestPresenting = false
    @Published var isChoosingFile = false
    @Published var errorMessage: String?

    @Published var tracesCpu = false {
        didSet { emulator.tracesCpu = tracesCpu }
    }
    @Published var logsGpuCommands = false {
        didSet { emulator.logsGpuCommands = logsGpuCommands }
    }

    var canRun: Bool { state == .paused }
    var canPause: Bool { state == .running }
    var canReset: Bool { state != .empty }

    private var previousValues: [UInt64] = []
    private var nextSequence: UInt64 = 0
    private var refreshTask: Task<Void, Never>?

    init() {
        refresh()
        refreshTask = Task { [weak self] in
            while !Task.isCancelled {
                try? await Task.sleep(for: .milliseconds(100))
                self?.refresh()
            }
        }
    }

    deinit {
        refreshTask?.cancel()
    }

    func load(_ result: Result<URL, Error>) {
        attempt {
            try emulator.loadExecutable(at: result.get())
        }
    }

    func run() {
        emulator.run()
        refresh()
    }

    func pause() {
        emulator.pause()
        refresh()
    }

    func step() {
        emulator.step()
        refresh()
    }

    func reset() {
        attempt { try emulator.reset() }
    }

    func setTestScene(_ enabled: Bool) {
        attempt {
            if enabled {
                try emulator.startTestScene()
            } else {
                emulator.stopTestScene()
            }
        }
    }

    func playTestTone() {
        attempt { try emulator.playTestTone() }
    }

    func clearConsole() {
        lines.removeAll()
    }

    private func attempt(_ body: () throws -> Void) {
        do {
            try body()
        } catch {
            errorMessage = error.localizedDescription
        }
        refresh()
    }

    private func refresh() {
        updateState(from: emulator.snapshot)
        append(emulator.drainLog())
        if isRenderingTestScene != emulator.isRenderingTestScene {
            isRenderingTestScene = emulator.isRenderingTestScene
        }
        if isGuestPresenting != emulator.isGuestPresenting {
            isGuestPresenting = emulator.isGuestPresenting
        }
    }

    /// Publishes only what changed, so that an idle emulator causes no view updates.
    private func updateState(from snapshot: MXSnapshot) {
        if state != snapshot.state { state = snapshot.state }
        if status != snapshot.status { status = snapshot.status }
        if nextInstruction != snapshot.nextInstruction {
            nextInstruction = snapshot.nextInstruction
        }
        if instructionCount != snapshot.instructionCount {
            instructionCount = snapshot.instructionCount
        }

        let names = Self.registerNames + ["RIP", "RFLAGS"]
        let values = (0..<16).map { snapshot.generalRegister(at: $0) }
            + [snapshot.rip, snapshot.rflags]
        guard values != previousValues else { return }
        registers = names.indices.map { index in
            Register(
                id: names[index], value: values[index],
                changed: !previousValues.isEmpty && previousValues[index] != values[index])
        }
        previousValues = values
    }

    private func append(_ entries: [MXLogEntry]) {
        guard let first = entries.first, let last = entries.last else { return }
        var updated = lines
        if first.sequence > nextSequence {
            // Numbered like the last dropped entry, which keeps line identifiers unique.
            updated.append(ConsoleLine(
                id: first.sequence - 1, channel: .loader, level: .warning,
                text: "… \(first.sequence - nextSequence) lines dropped …"))
        }
        updated += entries.map {
            ConsoleLine(id: $0.sequence, channel: $0.channel, level: $0.level, text: $0.text)
        }
        nextSequence = last.sequence + 1
        lines = Array(updated.suffix(Self.maximumLines))
    }
}
