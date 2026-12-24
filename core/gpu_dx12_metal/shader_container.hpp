// The DXBC container: the file format of every compiled HLSL shader and serialized root signature.
//
//   header   "DXBC", 16-byte digest, version, total size, part count, part offsets
//   parts    a four-character name, a size, and that many bytes
//
// Shader model 5 code is in a SHEX or SHDR part as DXBC tokens. Shader model 6 code is in a DXIL
// part as LLVM 3.7 bitcode. This parser reads the headers of both and checks every bound, but does
// not look inside the code. It does not verify the digest.
#pragma once

#include "gpu_dx12_metal/device.hpp"

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace macx::gpu {

// D3D12_SHADER_VERSION_TYPE and its shader model 6 extensions.
enum class ShaderStage : uint32_t {
    Pixel = 0, Vertex = 1, Geometry = 2, Hull = 3, Domain = 4, Compute = 5, Library = 6,
    Mesh = 13, Amplification = 14,
};
const char* toString(ShaderStage stage);

struct ShaderProgram {
    enum class Encoding { Dxbc, Dxil };
    Encoding encoding = Encoding::Dxbc;
    ShaderStage stage = ShaderStage::Pixel;
    uint32_t modelMajor = 0;
    uint32_t modelMinor = 0;
    // DXIL only.
    uint32_t dxilMajor = 0;
    uint32_t dxilMinor = 0;
    // The tokens that follow the DXBC program header, or the LLVM bitcode.
    std::span<const uint8_t> code;

    std::string profile() const; // As given to the compiler, for example "vs_6_0".
};

class ShaderContainer {
public:
    struct Part {
        std::array<char, 4> name{};
        std::span<const uint8_t> data;
    };

    // Throws GpuError if `bytes` is not a well-formed container.
    explicit ShaderContainer(std::vector<uint8_t> bytes);
    ShaderContainer(ShaderContainer&&) = default; // Keeps the parts valid; a copy would not.
    ShaderContainer& operator=(ShaderContainer&&) = default;

    const std::vector<Part>& parts() const { return parts_; }
    const Part* find(std::string_view name) const; // The first with that name, or null.

    // The shader in this container. Throws GpuError if there is none or its header is corrupt.
    ShaderProgram program() const;

private:
    std::vector<uint8_t> bytes_;
    std::vector<Part> parts_;
};

// Reads the root signature (RTS0 part) of a container, versions 1.0 and 1.1.
RootSignatureDesc parseRootSignature(const ShaderContainer& container);

} // namespace macx::gpu
