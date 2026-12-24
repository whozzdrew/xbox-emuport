#include "gpu_dx12_metal/shader_container.hpp"

#include "common/log.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <string_view>
#include <utility>

namespace macx::gpu {
namespace {

static_assert(std::endian::native == std::endian::little);

// Bounds-checked little-endian reads.
class Reader {
public:
    Reader(std::span<const uint8_t> bytes, const char* what) : bytes_(bytes), what_(what) {}

    std::span<const uint8_t> slice(uint64_t offset, uint64_t size) const {
        if (offset > bytes_.size() || size > bytes_.size() - offset) {
            throw GpuError(std::string(what_) + " is truncated");
        }
        return bytes_.subspan(static_cast<size_t>(offset), static_cast<size_t>(size));
    }
    template <typename T>
    T read(uint64_t offset) const {
        T value;
        std::memcpy(&value, slice(offset, sizeof(T)).data(), sizeof(T));
        return value;
    }

private:
    std::span<const uint8_t> bytes_;
    const char* what_;
};

constexpr uint32_t fourCc(const char (&text)[5]) {
    uint32_t out = 0;
    for (size_t i = 0; i < 4; ++i) {
        out |= static_cast<uint32_t>(static_cast<uint8_t>(text[i])) << (i * 8);
    }
    return out;
}

const char* profilePrefix(ShaderStage stage) {
    switch (stage) {
    case ShaderStage::Pixel: return "ps";
    case ShaderStage::Vertex: return "vs";
    case ShaderStage::Geometry: return "gs";
    case ShaderStage::Hull: return "hs";
    case ShaderStage::Domain: return "ds";
    case ShaderStage::Compute: return "cs";
    case ShaderStage::Library: return "lib";
    case ShaderStage::Mesh: return "ms";
    case ShaderStage::Amplification: return "as";
    }
    return "?";
}

ShaderStage toStage(uint32_t value) {
    if (value > static_cast<uint32_t>(ShaderStage::Library) &&
        value != static_cast<uint32_t>(ShaderStage::Mesh) &&
        value != static_cast<uint32_t>(ShaderStage::Amplification)) {
        throw UnimplementedGpuFeature(strf("shader stage %u", value));
    }
    return static_cast<ShaderStage>(value);
}

} // namespace

const char* toString(ShaderStage stage) {
    switch (stage) {
    case ShaderStage::Pixel: return "pixel";
    case ShaderStage::Vertex: return "vertex";
    case ShaderStage::Geometry: return "geometry";
    case ShaderStage::Hull: return "hull";
    case ShaderStage::Domain: return "domain";
    case ShaderStage::Compute: return "compute";
    case ShaderStage::Library: return "library";
    case ShaderStage::Mesh: return "mesh";
    case ShaderStage::Amplification: return "amplification";
    }
    return "?";
}

std::string ShaderProgram::profile() const {
    return strf("%s_%u_%u", profilePrefix(stage), modelMajor, modelMinor);
}

ShaderContainer::ShaderContainer(std::vector<uint8_t> bytes) : bytes_(std::move(bytes)) {
    constexpr uint64_t kOffsets = 32; // Of the part offset array: the size of the fixed header.
    const Reader header(bytes_, "shader container");
    if (header.read<uint32_t>(0) != fourCc("DXBC")) {
        throw GpuError("not a DXBC container");
    }
    if (const auto major = header.read<uint16_t>(20); major != 1) {
        throw UnimplementedGpuFeature(strf("DXBC container version %u", unsigned{major}));
    }
    const auto size = header.read<uint32_t>(24);
    const auto count = header.read<uint32_t>(28);
    const Reader file(header.slice(0, size), "shader container");
    file.slice(kOffsets, uint64_t{count} * 4); // Before trusting the count.
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t offset = file.read<uint32_t>(kOffsets + uint64_t{i} * 4);
        Part part;
        std::memcpy(part.name.data(), file.slice(offset, 4).data(), 4);
        part.data = file.slice(offset + 8, file.read<uint32_t>(offset + 4));
        parts_.push_back(part);
    }
}

const ShaderContainer::Part* ShaderContainer::find(std::string_view name) const {
    const auto it = std::find_if(parts_.begin(), parts_.end(), [&](const Part& part) {
        return std::string_view(part.name.data(), part.name.size()) == name;
    });
    return it != parts_.end() ? &*it : nullptr;
}

ShaderProgram ShaderContainer::program() const {
    // Both formats start with the same two words: a version, and the size in 32-bit words. When a
    // container has both, as some tools emit, the DXIL is the one Direct3D 12 uses.
    const Part* dxil = find("DXIL");
    const Part* part = dxil != nullptr ? dxil : find("SHEX");
    if (part == nullptr) {
        part = find("SHDR");
    }
    if (part == nullptr) {
        throw GpuError("the container holds no shader code");
    }
    const Reader reader(part->data, "shader program");
    const auto version = reader.read<uint32_t>(0);
    const uint64_t size = uint64_t{reader.read<uint32_t>(4)} * 4;
    reader.slice(0, size);

    ShaderProgram program;
    program.stage = toStage(version >> 16);
    program.modelMajor = version >> 4 & 0xF;
    program.modelMinor = version & 0xF;
    if (dxil == nullptr) {
        if (size < 8) {
            throw GpuError("shader program is truncated");
        }
        program.code = reader.slice(8, size - 8);
        return program;
    }

    constexpr uint64_t kBitcodeHeader = 8;
    program.encoding = ShaderProgram::Encoding::Dxil;
    if (reader.read<uint32_t>(kBitcodeHeader) != fourCc("DXIL")) {
        throw GpuError("the DXIL part has no bitcode header");
    }
    const auto dxilVersion = reader.read<uint32_t>(kBitcodeHeader + 4);
    program.dxilMajor = dxilVersion >> 8 & 0xFF;
    program.dxilMinor = dxilVersion & 0xFF;
    // The offset counts from the bitcode header.
    program.code = reader.slice(kBitcodeHeader + reader.read<uint32_t>(kBitcodeHeader + 8),
                                reader.read<uint32_t>(kBitcodeHeader + 12));
    constexpr uint8_t kBitcodeMagic[4] = {'B', 'C', 0xC0, 0xDE};
    if (program.code.size() < 4 || std::memcmp(program.code.data(), kBitcodeMagic, 4) != 0) {
        throw GpuError("the DXIL part does not contain LLVM bitcode");
    }
    return program;
}

// --- Root signatures ------------------------------------------------------------------------------

namespace {

RootParameter parseTable(const Reader& data, uint64_t offset, bool hasFlags) {
    constexpr uint32_t kAppend = 0xFFFFFFFF; // Also: an unbounded number of descriptors.
    const auto count = data.read<uint32_t>(offset);
    const uint64_t ranges = data.read<uint32_t>(offset + 4);
    const uint64_t stride = hasFlags ? 24 : 20;
    data.slice(ranges, count * stride);

    RootParameter table;
    table.type = RootParameter::Type::DescriptorTable;
    uint64_t next = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t at = ranges + i * stride;
        const auto type = data.read<uint32_t>(at);
        if (type > static_cast<uint32_t>(DescriptorRange::Type::Sampler)) {
            throw GpuError("bad descriptor range type");
        }
        DescriptorRange range;
        range.type = static_cast<DescriptorRange::Type>(type);
        range.count = data.read<uint32_t>(at + 4);
        range.baseShaderRegister = data.read<uint32_t>(at + 8);
        range.registerSpace = data.read<uint32_t>(at + 12);
        const auto tableOffset = data.read<uint32_t>(at + stride - 4);
        if (range.count == kAppend) {
            throw UnimplementedGpuFeature("unbounded descriptor ranges");
        }
        const uint64_t start = tableOffset == kAppend ? next : tableOffset;
        next = start + range.count;
        if (next > kAppend) {
            throw GpuError("descriptor table is too large");
        }
        range.tableOffset = static_cast<uint32_t>(start);
        table.count = std::max(table.count, static_cast<uint32_t>(next));

        const DescriptorHeapType heap = range.type == DescriptorRange::Type::Sampler
                                            ? DescriptorHeapType::Sampler
                                            : DescriptorHeapType::CbvSrvUav;
        if (i > 0 && heap != table.heapType) {
            throw GpuError("descriptor table mixes samplers with other descriptors");
        }
        table.heapType = heap;
        table.ranges.push_back(range);
    }
    return table;
}

} // namespace

RootSignatureDesc parseRootSignature(const ShaderContainer& container) {
    const ShaderContainer::Part* part = container.find("RTS0");
    if (part == nullptr) {
        throw GpuError("the container holds no root signature");
    }
    const Reader data(part->data, "root signature");
    const auto version = data.read<uint32_t>(0);
    if (version != 1 && version != 2) { // D3D_ROOT_SIGNATURE_VERSION_1_0 and 1_1
        throw UnimplementedGpuFeature(strf("root signature version %u", version));
    }
    const bool hasFlags = version == 2;
    const auto count = data.read<uint32_t>(4);
    const uint64_t parameters = data.read<uint32_t>(8);
    if (data.read<uint32_t>(12) != 0) {
        throw UnimplementedGpuFeature("static samplers");
    }
    constexpr uint64_t kParameterSize = 12;
    data.slice(parameters, count * kParameterSize);

    RootSignatureDesc out;
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t at = parameters + i * kParameterSize;
        const auto type = data.read<uint32_t>(at);
        const uint64_t body = data.read<uint32_t>(at + 8); // at + 4 is the shader visibility.
        if (type == static_cast<uint32_t>(RootParameter::Type::DescriptorTable)) {
            out.push_back(parseTable(data, body, hasFlags));
            continue;
        }
        RootParameter parameter;
        parameter.shaderRegister = data.read<uint32_t>(body);
        parameter.registerSpace = data.read<uint32_t>(body + 4);
        switch (type) {
        case 1:
            parameter.type = RootParameter::Type::Constants;
            parameter.count = data.read<uint32_t>(body + 8);
            break;
        case 2: parameter.type = RootParameter::Type::Cbv; break;
        case 3: parameter.type = RootParameter::Type::Srv; break;
        case 4: throw UnimplementedGpuFeature("root unordered access views");
        default: throw GpuError("bad root parameter type");
        }
        out.push_back(std::move(parameter));
    }
    return out;
}

} // namespace macx::gpu
