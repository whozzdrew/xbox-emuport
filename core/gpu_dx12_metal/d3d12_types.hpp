// Direct3D 12 vocabulary types. Enumerator values match the public D3D12 and DXGI headers, so guest
// structures can later be converted with a cast.
#pragma once

#include <array>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace macx::gpu {

// The caller broke a Direct3D 12 rule; what() says which.
class GpuError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// Valid Direct3D 12 usage that this layer does not translate yet.
class UnimplementedGpuFeature : public GpuError {
public:
    explicit UnimplementedGpuFeature(const std::string& feature)
        : GpuError("unimplemented GPU feature: " + feature) {}
};

enum class Format : uint32_t { // DXGI_FORMAT
    Unknown = 0,
    R32G32B32A32_Float = 2,
    R32G32B32_Float = 6,
    R16G16B16A16_Float = 10,
    R32G32_Float = 16,
    R10G10B10A2_Unorm = 24,
    R8G8B8A8_Unorm = 28,
    R8G8B8A8_Unorm_Srgb = 29,
    D32_Float = 40,
    R32_Float = 41,
    R32_Uint = 42,
    R16_Uint = 57,
    R8_Unorm = 61,
    B8G8R8A8_Unorm = 87,
    B8G8R8A8_Unorm_Srgb = 91,
};
// Throws UnimplementedGpuFeature for formats not listed above.
uint32_t bytesPerTexel(Format format);
// True if a view of `view` may alias a texture created as `resource`: equal, or differing in sRGB.
bool viewCompatible(Format resource, Format view);

enum class HeapType : uint32_t { Default = 1, Upload = 2, Readback = 3 };
enum class ResourceDimension : uint32_t { Buffer = 1, Texture2D = 3 };

namespace resource_flag {
inline constexpr uint32_t kNone = 0;
inline constexpr uint32_t kAllowRenderTarget = 0x1;
inline constexpr uint32_t kAllowDepthStencil = 0x2;
} // namespace resource_flag

enum class ResourceState : uint32_t { // A bit set, as in D3D12_RESOURCE_STATES.
    Common = 0, // Also PRESENT.
    VertexAndConstantBuffer = 0x1,
    IndexBuffer = 0x2,
    RenderTarget = 0x4,
    UnorderedAccess = 0x8,
    DepthWrite = 0x10,
    DepthRead = 0x20,
    NonPixelShaderResource = 0x40,
    PixelShaderResource = 0x80,
    CopyDest = 0x400,
    CopySource = 0x800,
    GenericRead = 0xAC3,
};

struct ResourceDesc {
    ResourceDimension dimension = ResourceDimension::Buffer;
    uint64_t width = 0; // Bytes, for a buffer.
    uint32_t height = 1;
    uint16_t mipLevels = 1;
    Format format = Format::Unknown;
    uint32_t flags = resource_flag::kNone;

    static ResourceDesc buffer(uint64_t size) { return {ResourceDimension::Buffer, size}; }
    static ResourceDesc texture2D(Format format, uint32_t width, uint32_t height,
                                  uint32_t flags = resource_flag::kNone, uint16_t mipLevels = 1) {
        return {ResourceDimension::Texture2D, width, height, mipLevels, format, flags};
    }
};

struct Viewport {
    float x = 0, y = 0, width = 0, height = 0, minDepth = 0, maxDepth = 1;
};
struct Rect {
    int32_t left = 0, top = 0, right = 0, bottom = 0;
};

enum class PrimitiveTopology : uint32_t {
    Undefined = 0,
    PointList = 1,
    LineList = 2,
    LineStrip = 3,
    TriangleList = 4,
    TriangleStrip = 5,
};
enum class TopologyType : uint32_t { Point = 1, Line = 2, Triangle = 3 };

struct VertexBufferView {
    uint64_t bufferLocation = 0; // GPU virtual address
    uint32_t sizeInBytes = 0;
    uint32_t strideInBytes = 0;
};
struct IndexBufferView {
    uint64_t bufferLocation = 0;
    uint32_t sizeInBytes = 0;
    Format format = Format::Unknown; // R16_Uint or R32_Uint
};

enum class DescriptorHeapType : uint32_t { CbvSrvUav = 0, Sampler = 1, Rtv = 2, Dsv = 3 };

enum class ComparisonFunc : uint32_t {
    Never = 1, Less, Equal, LessEqual, Greater, NotEqual, GreaterEqual, Always,
};
enum class TextureAddressMode : uint32_t { Wrap = 1, Mirror, Clamp, Border, MirrorOnce };

struct SamplerDesc {
    // D3D12_FILTER bits: 0x01 linear mip, 0x04 linear mag, 0x10 linear min, 0x40 anisotropic,
    // 0x80 comparison.
    uint32_t filter = 0x15;
    TextureAddressMode addressU = TextureAddressMode::Clamp;
    TextureAddressMode addressV = TextureAddressMode::Clamp;
    TextureAddressMode addressW = TextureAddressMode::Clamp;
    uint32_t maxAnisotropy = 1;
    ComparisonFunc comparison = ComparisonFunc::Never;
    float minLod = 0;
    float maxLod = 3.402823466e+38f;
};

// --- Root signatures and pipelines ---------------------------------------------------------------

struct DescriptorRange {
    enum class Type : uint32_t { Srv = 0, Uav = 1, Cbv = 2, Sampler = 3 };
    Type type = Type::Srv;
    uint32_t count = 0;
    uint32_t baseShaderRegister = 0;
    uint32_t registerSpace = 0;
    uint32_t tableOffset = 0; // In descriptors, from the start of the table.
};
struct RootParameter {
    enum class Type : uint32_t { DescriptorTable = 0, Constants = 1, Cbv = 2, Srv = 3 };
    Type type = Type::Constants;
    uint32_t count = 0; // 32-bit constants, or descriptors in the table. Unused for CBV and SRV.
    DescriptorHeapType heapType = DescriptorHeapType::CbvSrvUav; // DescriptorTable only.
    // Where HLSL sees the parameter. Only shader translation needs these: MSL uses the slots below.
    uint32_t shaderRegister = 0;
    uint32_t registerSpace = 0;
    std::vector<DescriptorRange> ranges{}; // DescriptorTable only.
};
using RootSignatureDesc = std::vector<RootParameter>;

// How root signatures and vertex buffers map onto Metal's 31 per-stage buffer slots. Shaders must
// follow it: root parameter N is [[buffer(N)]] in both stages, and input element N is
// [[attribute(N)]]. Descriptor tables point at an array of DescriptorEntry.
inline constexpr uint32_t kMaxRootParameters = 16;
inline constexpr uint32_t kFirstVertexBufferIndex = 16;
inline constexpr uint32_t kMaxVertexBuffers = 15;
inline constexpr uint32_t kMaxRootConstants = 64; // The Direct3D limit on a whole root signature.
inline constexpr uint32_t kMaxRenderTargets = 8;

enum class BlendFactor : uint32_t {
    Zero = 1, One = 2, SrcColor = 3, InvSrcColor = 4, SrcAlpha = 5, InvSrcAlpha = 6,
    DestAlpha = 7, InvDestAlpha = 8, DestColor = 9, InvDestColor = 10, SrcAlphaSat = 11,
};
enum class BlendOp : uint32_t { Add = 1, Subtract, RevSubtract, Min, Max };
enum class CullMode : uint32_t { None = 1, Front, Back };
enum class FillMode : uint32_t { Wireframe = 2, Solid = 3 };

struct RenderTargetBlend {
    bool enable = false;
    BlendFactor src = BlendFactor::One, dest = BlendFactor::Zero;
    BlendOp op = BlendOp::Add;
    BlendFactor srcAlpha = BlendFactor::One, destAlpha = BlendFactor::Zero;
    BlendOp opAlpha = BlendOp::Add;
    uint8_t writeMask = 0xF; // Bit 0 red, 1 green, 2 blue, 3 alpha.
};
struct InputElement {
    Format format = Format::Unknown;
    uint32_t inputSlot = 0;
    uint32_t alignedByteOffset = 0;
    uint32_t instanceStepRate = 0; // 0: per-vertex data.
};
struct ShaderBytecode {
    std::string msl; // Metal Shading Language source.
    std::string entryPoint;
    std::vector<uint8_t> dxil; // No backend accepts it: see IShaderTranslator.
};
struct GraphicsPipelineDesc {
    ShaderBytecode vs, ps;
    std::vector<InputElement> inputLayout;
    std::array<RenderTargetBlend, kMaxRenderTargets> blend{};
    CullMode cullMode = CullMode::Back;
    FillMode fillMode = FillMode::Solid;
    bool frontCounterClockwise = false;
    bool depthEnable = false;
    bool depthWrite = true;
    ComparisonFunc depthFunc = ComparisonFunc::Less;
    TopologyType topologyType = TopologyType::Triangle;
    std::vector<Format> rtvFormats;
    Format dsvFormat = Format::Unknown;
};

} // namespace macx::gpu
