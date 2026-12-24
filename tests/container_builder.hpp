// Builds DXBC containers for tests, following the format described in shader_container.hpp.
#pragma once

#include <cstdint>
#include <cstring>
#include <string_view>
#include <utility>
#include <vector>

namespace macx::test {

using Bytes = std::vector<uint8_t>;

inline Bytes words(const std::vector<uint32_t>& values) {
    Bytes out(values.size() * 4);
    std::memcpy(out.data(), values.data(), out.size());
    return out;
}

inline Bytes container(const std::vector<std::pair<std::string_view, Bytes>>& parts) {
    std::vector<uint32_t> header(8 + parts.size());
    std::memcpy(header.data(), "DXBC", 4);
    header[5] = 1; // Version 1.0
    header[7] = static_cast<uint32_t>(parts.size());
    Bytes body;
    for (size_t i = 0; i < parts.size(); ++i) {
        const auto& [name, data] = parts[i];
        header[8 + i] = static_cast<uint32_t>(header.size() * 4 + body.size());
        body.insert(body.end(), name.begin(), name.end());
        const Bytes size = words({static_cast<uint32_t>(data.size())});
        body.insert(body.end(), size.begin(), size.end());
        body.insert(body.end(), data.begin(), data.end());
    }
    header[6] = static_cast<uint32_t>(header.size() * 4 + body.size());
    Bytes out = words(header);
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

// A DXIL part. `payload` stands in for the bitcode after its magic number.
inline Bytes dxilPart(uint32_t stage, uint32_t major, uint32_t minor, uint32_t payload) {
    return words({stage << 16 | major << 4 | minor, 8, 0x4C495844 /* DXIL */, 0x100, 16, 8,
                  0xDEC04342 /* BC C0DE */, payload});
}

} // namespace macx::test
