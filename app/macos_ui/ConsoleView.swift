import MacXBridge
import SwiftUI

struct ConsoleView: View {
    @ObservedObject var model: EmulatorModel
    @State private var filter = Filter.all
    @State private var follows = true

    enum Filter: String, CaseIterable, Identifiable {
        case all = "All"
        case guest = "Guest"
        case cpu = "CPU"
        case hle = "HLE"
        case gpu = "GPU"

        var id: Self { self }

        func includes(_ channel: MXLogChannel) -> Bool {
            switch self {
            case .all: return true
            case .guest: return channel == .guest
            case .cpu: return channel == .cpu
            case .hle: return channel == .hle || channel == .loader
            case .gpu: return channel == .gpu
            }
        }
    }

    var body: some View {
        VStack(spacing: 0) {
            HStack {
                Picker("Channel", selection: $filter) {
                    ForEach(Filter.allCases) { Text($0.rawValue).tag($0) }
                }
                .pickerStyle(.segmented)
                .labelsHidden()
                .fixedSize()
                Toggle("Trace CPU", isOn: $model.tracesCpu)
                Toggle("Log GPU", isOn: $model.logsGpuCommands)
                Spacer()
                Toggle("Follow", isOn: $follows)
                Button("Clear") { model.clearConsole() }
            }
            .controlSize(.small)
            .padding(6)
            Divider()
            ScrollViewReader { proxy in
                ScrollView {
                    LazyVStack(alignment: .leading, spacing: 1) {
                        ForEach(model.lines.filter { filter.includes($0.channel) }) { line in
                            Text(line.text)
                                .foregroundStyle(color(for: line))
                                .frame(maxWidth: .infinity, alignment: .leading)
                                .textSelection(.enabled)
                        }
                    }
                    .font(.system(size: 11, design: .monospaced))
                    .padding(6)
                }
                .onChange(of: model.lines.last?.id) {
                    let last = model.lines.last { filter.includes($0.channel) }
                    if follows, let last {
                        proxy.scrollTo(last.id, anchor: .bottom)
                    }
                }
            }
        }
        .background(Color(nsColor: .textBackgroundColor))
    }

    private func color(for line: ConsoleLine) -> Color {
        switch line.level {
        case .error: return .red
        case .warning: return .orange
        case .debug: return .secondary
        default: return .primary
        }
    }
}
