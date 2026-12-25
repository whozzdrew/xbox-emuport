#include "gpu_dx12_metal/shader_translator.hpp"

#include "common/log.hpp"

namespace macx::gpu {
namespace {

class RefusingTranslator final : public IShaderTranslator {
public:
    ShaderBytecode translate(const ShaderTranslationRequest& request) override {
        const ShaderProgram program = inspectShader(request);
        const std::string format =
            program.encoding == ShaderProgram::Encoding::Dxil
                ? strf("DXIL %u.%u", program.dxilMajor, program.dxilMinor)
                : std::string("DXBC");
        const std::string shader = strf("a %s shader (%s, %zu bytes of code)",
                                        program.profile().c_str(), format.c_str(),
                                        program.code.size());
        std::string parts;
        for (const auto& part : request.container.parts()) {
            parts += ' ';
            for (const char c : part.name) {
                parts += c >= ' ' && c <= '~' ? c : '?';
            }
        }
        log(LogChannel::Gpu, LogLevel::Error,
            "unsupported shader format: " + shader + " for the " + toString(request.stage) +
                " stage. Nothing translates it to Metal. Container parts:" + parts);
        throw UnimplementedGpuFeature("translating " + shader);
    }
};

} // namespace

ShaderProgram inspectShader(const ShaderTranslationRequest& request) {
    ShaderProgram program = request.container.program();
    if (program.stage != request.stage) {
        throw GpuError(strf("a %s shader is used as the %s shader", toString(program.stage),
                            toString(request.stage)));
    }
    return program;
}

std::unique_ptr<IShaderTranslator> makeShaderTranslator() {
    return std::make_unique<RefusingTranslator>();
}

} // namespace macx::gpu
