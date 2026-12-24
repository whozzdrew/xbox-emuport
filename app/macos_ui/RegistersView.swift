import MacXBridge
import SwiftUI

struct RegistersView: View {
    @ObservedObject var model: EmulatorModel

    private static let flagBits: [(name: String, bit: UInt64)] = [
        ("CF", 0), ("PF", 2), ("AF", 4), ("ZF", 6), ("SF", 7), ("DF", 10), ("OF", 11),
    ]

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 10) {
                Grid(alignment: .leading, horizontalSpacing: 10, verticalSpacing: 3) {
                    ForEach(model.registers) { register in
                        GridRow {
                            Text(register.id)
                                .foregroundStyle(.secondary)
                            Text(hex(register.value))
                                .foregroundStyle(register.changed ? Color.orange : Color.primary)
                                .textSelection(.enabled)
                        }
                    }
                }
                HStack(spacing: 6) {
                    ForEach(Self.flagBits, id: \.name) { flag in
                        let isSet = (rflags >> flag.bit) & 1 == 1
                        Text(flag.name)
                            .fontWeight(isSet ? .bold : .regular)
                            .foregroundStyle(isSet ? .primary : .tertiary)
                            .accessibilityLabel("\(flag.name) \(isSet ? "set" : "clear")")
                    }
                }
                if !model.nextInstruction.isEmpty {
                    VStack(alignment: .leading, spacing: 3) {
                        Text("Next instruction")
                            .font(.caption)
                            .foregroundStyle(.secondary)
                        Text(model.nextInstruction)
                            .textSelection(.enabled)
                    }
                }
            }
            .font(.system(size: 12, design: .monospaced))
            .frame(maxWidth: .infinity, alignment: .leading)
            .padding(10)
        }
    }

    private var rflags: UInt64 {
        model.registers.last?.value ?? 0
    }

    private func hex(_ value: UInt64) -> String {
        let digits = String(value, radix: 16)
        return String(repeating: "0", count: 16 - digits.count) + digits
    }
}
