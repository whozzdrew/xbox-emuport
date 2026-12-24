// COM objects implemented by the host.
//
// The guest sees what COM specifies: a pointer to memory whose first word points at a vtable. Each
// vtable entry is an HLE slot, so a method call reaches the host exactly like an import, and a
// method without an implementation raises UnimplementedSyscallException with its arguments. State
// and reference counts live on the host, where guest bugs cannot corrupt them.
#pragma once

#include "os_hle/guest_process.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace macx::os {

struct Guid {
    std::array<uint8_t, 16> bytes{};
    bool operator==(const Guid&) const = default;
};
// Arguments as in DEFINE_GUID. The first three fields are stored little-endian.
constexpr Guid makeGuid(uint32_t a, uint16_t b, uint16_t c, std::array<uint8_t, 8> d) {
    Guid out;
    for (size_t i = 0; i < 4; ++i) {
        out.bytes[i] = static_cast<uint8_t>(a >> (i * 8));
    }
    for (size_t i = 0; i < 2; ++i) {
        out.bytes[4 + i] = static_cast<uint8_t>(b >> (i * 8));
        out.bytes[6 + i] = static_cast<uint8_t>(c >> (i * 8));
    }
    for (size_t i = 0; i < 8; ++i) {
        out.bytes[8 + i] = d[i];
    }
    return out;
}

namespace hresult {
inline constexpr uint32_t kOk = 0;
inline constexpr uint32_t kFalse = 1;
inline constexpr uint32_t kNoInterface = 0x80004002;
inline constexpr uint32_t kPointer = 0x80004003;
inline constexpr uint32_t kFail = 0x80004005;
inline constexpr uint32_t kOutOfMemory = 0x8007000E;
inline constexpr uint32_t kInvalidArg = 0x80070057;
} // namespace hresult

// Host state behind a guest COM pointer.
class ComObject {
public:
    virtual ~ComObject() = default;
    // The guest dropped its last reference, or creation failed. Undo guest-visible effects here
    // rather than in the destructor, which also runs while the whole process is being torn down.
    virtual void released() {}
};

struct ComMethod {
    const char* name;
    HleFunction function; // Empty: raises UnimplementedSyscallException when called.
};
struct ComInterface {
    std::string name;
    std::vector<Guid> iids; // What QueryInterface accepts besides IUnknown.
    // Every method in vtable order. Leaves out IUnknown's, which ComRuntime implements.
    std::vector<ComMethod> methods;
    bool hasUnknown = true; // XAudio2 voices are COM-like objects without IUnknown.
};

class ComRuntime {
public:
    // Must not outlive the process, and must be kept alive by the functions registered with it.
    ComRuntime(GuestProcess& process, std::string module);

    void define(ComInterface interface);

    // Returns the guest pointer to a new object with one reference. A parent stays alive as long
    // as its children.
    GuestAddr create(const std::string& interface, std::unique_ptr<ComObject> object,
                     GuestAddr parent = 0);

    // The object behind a guest pointer. Faults, as dereferencing it would on hardware, if it is
    // not a live object of this type.
    template <typename T>
    T& get(GuestAddr address) const {
        if (T* object = dynamic_cast<T*>(find(address))) {
            return *object;
        }
        fault(address);
    }
    // The `this` argument of a method.
    template <typename T>
    T& self(const HleCall& call) const {
        return get<T>(call.arg(0));
    }
    // The same, but null instead of a fault.
    template <typename T>
    T* tryGet(GuestAddr address) const {
        return dynamic_cast<T*>(find(address));
    }
    GuestAddr parentOf(GuestAddr address) const;

    // Stores `address` with a new reference in *out if it implements the IID at `iid`.
    uint32_t queryInterface(GuestAddr address, GuestAddr iid, GuestAddr out);
    // Hands a newly created object to the guest as a creation function does: queries it for `iid`,
    // then drops the creation reference.
    uint32_t handOver(GuestAddr created, GuestAddr iid, GuestAddr out);
    void addRef(GuestAddr address) { ++live(address).references; }
    uint32_t release(GuestAddr address);
    uint32_t references(GuestAddr address) { return live(address).references; }

    GuestProcess& process() const { return process_; }

private:
    struct Interface {
        std::vector<std::string> methods;
        std::vector<Guid> iids;
        GuestAddr vtable = 0; // Built when the first object is created.
    };
    struct Live {
        const Interface* interface;
        std::unique_ptr<ComObject> object;
        uint32_t references;
        GuestAddr parent;
    };

    ComObject* find(GuestAddr address) const;
    [[noreturn]] void fault(GuestAddr address) const;
    Live& live(GuestAddr address);

    GuestProcess& process_;
    std::string module_;
    std::unordered_map<std::string, Interface> interfaces_;
    std::unordered_map<GuestAddr, Live> objects_;
};

} // namespace macx::os
