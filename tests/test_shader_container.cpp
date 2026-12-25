// The DXBC/DXIL container parser and the shader translation boundary.
#include "common/log.hpp"
#include "gpu_dx12_metal/shader_translator.hpp"
#include "tests/check.hpp"
#include "tests/container_builder.hpp"

#include <string>

using namespace macx;
using namespace macx::gpu;
using namespace macx::test;

namespace {

std::string message(const auto& body) {
    try {
        body();
    } catch (const UnimplementedGpuFeature& error) {
        return error.what();
    } catch (const GpuError& error) {
        return std::string("GpuError: ") + error.what();
    }
    return {};
}

void testPrograms() {
    const ShaderContainer dxil(container({{"SFI0", Bytes(8)}, {"DXIL", dxilPart(1, 6, 5, 7)}}));
    CHECK(dxil.parts().size() == 2 && dxil.find("SFI0")->data.size() == 8);
    CHECK(dxil.find("RTS0") == nullptr);
    const ShaderProgram program = dxil.program();
    CHECK(program.encoding == ShaderProgram::Encoding::Dxil);
    CHECK(program.stage == ShaderStage::Vertex && program.profile() == "vs_6_5");
    CHECK(program.dxilMajor == 1 && program.dxilMinor == 0);
    CHECK(program.code.size() == 8 && program.code[0] == 'B' && program.code[4] == 7);

    const ShaderContainer dxbc(container({{"SHEX", words({0x50, 4, 0xAA, 0xBB})}}));
    CHECK(dxbc.program().encoding == ShaderProgram::Encoding::Dxbc);
    CHECK(dxbc.program().profile() == "ps_5_0" && dxbc.program().code.size() == 8);

    CHECK_THROWS(ShaderContainer({}), GpuError);
    CHECK_THROWS(ShaderContainer(Bytes(64)), GpuError);
    CHECK_THROWS(ShaderContainer(container({})).program(), GpuError);
    CHECK_THROWS(ShaderContainer(container({{"DXIL", words({0x10060, 2})}})).program(), GpuError);
    CHECK_THROWS(ShaderContainer(container({{"SHEX", words({0x50, 99})}})).program(), GpuError);
    Bytes notBitcode = dxilPart(1, 6, 0, 0);
    notBitcode[24] = 0;
    CHECK_THROWS(ShaderContainer(container({{"DXIL", notBitcode}})).program(), GpuError);
}

void testRootSignatures() {
    // Version 1.1: a table (two SRVs then a CBV), four constants at b1 space2, and a root CBV.
    std::vector<uint32_t> w = {2, 3, 24, 0, 0, 1};
    w.insert(w.end(), {0, 5, 60, 1, 0, 116, 2, 0, 128});               // 24: parameters
    w.insert(w.end(), {2, 68});                                        // 60: table
    w.insert(w.end(), {0, 2, 3, 1, 0, 0xFFFFFFFF});                    // 68: t3-t4 space1
    w.insert(w.end(), {2, 1, 0, 0, 0, 0xFFFFFFFF});                    // 92: b0
    w.insert(w.end(), {1, 2, 4});                                      // 116: b1 space2, 4 values
    w.insert(w.end(), {7, 0, 0});                                      // 128: b7
    const RootSignatureDesc desc =
        parseRootSignature(ShaderContainer(container({{"RTS0", words(w)}})));
    CHECK(desc.size() == 3);
    CHECK(desc[0].type == RootParameter::Type::DescriptorTable && desc[0].count == 3);
    CHECK(desc[0].heapType == DescriptorHeapType::CbvSrvUav && desc[0].ranges.size() == 2);
    CHECK(desc[0].ranges[0].baseShaderRegister == 3 && desc[0].ranges[0].registerSpace == 1);
    CHECK(desc[0].ranges[1].type == DescriptorRange::Type::Cbv);
    CHECK(desc[0].ranges[1].tableOffset == 2); // Appended
    CHECK(desc[1].type == RootParameter::Type::Constants && desc[1].count == 4);
    CHECK(desc[1].shaderRegister == 1 && desc[1].registerSpace == 2);
    CHECK(desc[2].type == RootParameter::Type::Cbv && desc[2].shaderRegister == 7);

    // Version 1.0 has no flags in its ranges.
    const Bytes v10 = words({1, 1, 24, 0, 0, 0, 0, 0, 36, 1, 44, 3, 2, 5, 0, 1});
    const RootSignatureDesc old = parseRootSignature(ShaderContainer(container({{"RTS0", v10}})));
    CHECK(old.size() == 1 && old[0].heapType == DescriptorHeapType::Sampler);
    CHECK(old[0].count == 3 && old[0].ranges[0].tableOffset == 1);
    CHECK(old[0].ranges[0].baseShaderRegister == 5);

    const auto parse = [](Bytes part) {
        return parseRootSignature(ShaderContainer(container({{"RTS0", std::move(part)}})));
    };
    CHECK(parse(words({1, 0, 24, 0, 24, 0})).empty());
    CHECK_THROWS(parse(words({1, 0, 24, 1, 24, 0})), UnimplementedGpuFeature); // Static sampler
    CHECK_THROWS(parse(words({3, 0, 24, 0, 24, 0})), UnimplementedGpuFeature);
    CHECK_THROWS(parse(words({1, 0xFFFFFFFF, 24, 0, 24, 0})), GpuError);
    CHECK_THROWS(parse(words({1, 1, 24, 0, 0, 0, 0, 0, 36, 1, 44, 0, 0xFFFFFFFF, 0, 0, 0})),
                 UnimplementedGpuFeature); // Unbounded
    CHECK_THROWS(parseRootSignature(ShaderContainer(container({}))), GpuError);
}

void testTranslationIsRefused() {
    const auto translator = makeShaderTranslator();
    const RootSignature rootSignature{RootSignatureDesc{}};
    const auto translate = [&](const Bytes& bytes, ShaderStage stage) {
        return message([&] {
            const ShaderContainer shader(bytes);
            translator->translate({shader, stage, rootSignature, {}});
        });
    };
    CHECK(translate(container({{"DXIL", dxilPart(0, 6, 0, 1)}}), ShaderStage::Pixel) ==
          "unimplemented GPU feature: translating a ps_6_0 shader (DXIL 1.0, 8 bytes of code)");
    std::string logged;
    setLogSink([&](LogChannel channel, LogLevel level, std::string_view text) {
        CHECK(channel == LogChannel::Gpu && level == LogLevel::Error);
        logged += text;
    });
    translate(container({{"SFI0", Bytes(8)}, {"DXIL", dxilPart(1, 6, 5, 3)}}), ShaderStage::Vertex);
    setLogSink({});
    CHECK(logged == "unsupported shader format: a vs_6_5 shader (DXIL 1.0, 8 bytes of code) for the "
                    "vertex stage. Nothing translates it to Metal. Container parts: SFI0 DXIL");
    CHECK(translate(container({{"SHDR", words({0x10040, 3, 1})}}), ShaderStage::Vertex) ==
          "unimplemented GPU feature: translating a vs_4_0 shader (DXBC, 4 bytes of code)");
    CHECK(translate(container({{"DXIL", dxilPart(0, 6, 0, 1)}}), ShaderStage::Vertex) ==
          "GpuError: a pixel shader is used as the vertex shader");
}

// Corrupt containers must be rejected or parsed, never read out of bounds. ASan checks the latter.
void testCorruption() {
    const Bytes rts = words({2, 1, 24, 0, 0, 0, 0, 0, 36, 1, 44, 0, 1, 0, 0, 0, 0});
    const Bytes good = container({{"RTS0", rts}, {"DXIL", dxilPart(1, 6, 0, 3)}});
    int accepted = 0;
    const auto attempt = [&](Bytes bytes) {
        for (const bool program : {false, true}) {
            try {
                const ShaderContainer parsed(bytes);
                if (program) {
                    const ShaderProgram result = parsed.program();
                    accepted += result.code.back() < 255;
                } else {
                    accepted += parseRootSignature(parsed).size() < 1000;
                }
            } catch (const GpuError&) {
            }
        }
    };
    attempt(good);
    CHECK(accepted == 2);
    for (size_t size = 0; size < good.size(); ++size) {
        attempt({good.begin(), good.begin() + static_cast<ptrdiff_t>(size)});
    }
    CHECK(accepted == 2); // Every truncation was noticed.
    for (size_t offset = 0; offset < good.size(); ++offset) {
        for (const int value : {0x00, 0x01, 0x7F, 0x80, 0xFC, 0xFF}) {
            Bytes bad = good;
            bad[offset] = static_cast<uint8_t>(value);
            attempt(std::move(bad));
        }
    }
}

} // namespace

int main() {
    testPrograms();
    testRootSignatures();
    testTranslationIsRefused();
    testCorruption();
    return testResult();
}
