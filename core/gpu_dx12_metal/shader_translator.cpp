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
        throw UnimplementedGpuFeature(strf("translating a %s shader (%s, %zu bytes of code)",
                                           program.profile().c_str(), format.c_str(),
                                           program.code.size()));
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
