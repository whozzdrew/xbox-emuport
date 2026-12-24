// The boundary between compiled HLSL and Metal shaders.
//
// Guest programs ship DXIL (or older DXBC) and Metal runs neither. A translator turns one shader
// into Metal Shading Language that follows the binding convention in d3d12_types.hpp. None exists
// yet: makeShaderTranslator() returns one that identifies the shader and then refuses it, so that a
// guest pipeline stops with a report instead of rendering something made up.
#pragma once

#include "gpu_dx12_metal/shader_container.hpp"

#include <memory>
#include <span>

namespace macx::gpu {

struct InputSemantic { // Input element N of the pipeline, which MSL reads as [[attribute(N)]].
    std::string name;
    uint32_t index = 0;
};

struct ShaderTranslationRequest {
    const ShaderContainer& container;
    ShaderStage stage; // Where the pipeline uses it.
    const RootSignature& rootSignature;
    std::span<const InputSemantic> inputLayout; // Vertex shaders only.
};

class IShaderTranslator {
public:
    virtual ~IShaderTranslator() = default;
    // Returns MSL source and its entry point. Throws GpuError if the shader is invalid, and
    // UnimplementedGpuFeature if it is valid but cannot be translated. Never returns a shader that
    // does something else.
    virtual ShaderBytecode translate(const ShaderTranslationRequest& request) = 0;
};

// Parses the container and checks that the shader fits the stage, for use by every translator.
ShaderProgram inspectShader(const ShaderTranslationRequest& request);

std::unique_ptr<IShaderTranslator> makeShaderTranslator();

} // namespace macx::gpu
