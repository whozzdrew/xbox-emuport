#include "os_hle/com.hpp"

#include "common/log.hpp"

#include <algorithm>
#include <cinttypes>
#include <new>
#include <stdexcept>
#include <utility>

namespace macx::os {
namespace {

constexpr Guid kIidUnknown = makeGuid(0, 0, 0, {0xC0, 0, 0, 0, 0, 0, 0, 0x46});

} // namespace

ComRuntime::ComRuntime(GuestProcess& process, std::string module)
    : process_(process), module_(std::move(module)) {}

void ComRuntime::define(ComInterface interface) {
    if (interface.hasUnknown) {
        interface.methods.insert(
            interface.methods.begin(),
            {{"QueryInterface",
              [this](HleCall& call) {
                  call.setReturn(queryInterface(call.arg(0), call.arg(1), call.arg(2)));
              }},
             {"AddRef", [this](HleCall& call) { call.setReturn(++live(call.arg(0)).references); }},
             {"Release", [this](HleCall& call) { call.setReturn(release(call.arg(0))); }}});
        interface.iids.push_back(kIidUnknown);
    }
    Interface& entry = interfaces_[interface.name];
    entry.iids = std::move(interface.iids);
    for (ComMethod& method : interface.methods) {
        entry.methods.push_back(interface.name + "::" + method.name);
        if (method.function) {
            process_.hle().add(module_, entry.methods.back(), std::move(method.function));
        }
    }
}

GuestAddr ComRuntime::create(const std::string& interface, std::unique_ptr<ComObject> object,
                             GuestAddr parent) {
    GuestMemory& memory = process_.memory();
    Interface& entry = interfaces_.at(interface);
    if (entry.vtable == 0) {
        const uint64_t size = entry.methods.size() * sizeof(GuestAddr);
        const GuestAddr vtable = memory.allocate(size, Prot::Read | Prot::Write, interface);
        for (size_t i = 0; i < entry.methods.size(); ++i) {
            memory.write<GuestAddr>(vtable + i * sizeof(GuestAddr),
                                    process_.hle().resolve(module_, entry.methods[i]));
        }
        memory.protect(vtable, size, Prot::Read);
        entry.vtable = vtable;
    }
    const GuestAddr address = process_.heap().allocate(sizeof(GuestAddr), false);
    if (address == 0) {
        object->released();
        throw std::bad_alloc();
    }
    memory.write<GuestAddr>(address, entry.vtable);
    if (parent != 0) {
        ++live(parent).references;
    }
    objects_[address] = Live{&entry, std::move(object), 1, parent};
    return address;
}

ComObject* ComRuntime::find(GuestAddr address) const {
    const auto it = objects_.find(address);
    return it != objects_.end() ? it->second.object.get() : nullptr;
}

void ComRuntime::fault(GuestAddr address) const {
    log(LogChannel::Hle, LogLevel::Error,
        strf("0x%" PRIx64 " is not a live %s object of the expected type", address,
             module_.c_str()));
    throw GuestFault(address, Access::Read, process_.memory().query(address).has_value());
}

ComRuntime::Live& ComRuntime::live(GuestAddr address) {
    const auto it = objects_.find(address);
    if (it == objects_.end()) {
        fault(address);
    }
    return it->second;
}

GuestAddr ComRuntime::parentOf(GuestAddr address) const {
    const auto it = objects_.find(address);
    return it != objects_.end() ? it->second.parent : 0;
}

uint32_t ComRuntime::queryInterface(GuestAddr address, GuestAddr iid, GuestAddr out) {
    if (out == 0) {
        return hresult::kPointer;
    }
    Live& object = live(address);
    const auto wanted = process_.memory().read<Guid>(iid);
    const auto& iids = object.interface->iids;
    const bool supported = std::find(iids.begin(), iids.end(), wanted) != iids.end();
    process_.memory().write<GuestAddr>(out, supported ? address : 0);
    if (!supported) {
        return hresult::kNoInterface;
    }
    ++object.references;
    return hresult::kOk;
}

uint32_t ComRuntime::handOver(GuestAddr created, GuestAddr iid, GuestAddr out) {
    uint32_t result = 0;
    try {
        result = queryInterface(created, iid, out);
    } catch (...) {
        release(created); // A bad pointer must not leak the object.
        throw;
    }
    release(created);
    return result;
}

uint32_t ComRuntime::release(GuestAddr address) {
    Live& object = live(address);
    if (--object.references != 0) {
        return object.references;
    }
    const GuestAddr parent = object.parent;
    const std::unique_ptr<ComObject> dying = std::move(object.object);
    objects_.erase(address);
    process_.heap().release(address);
    dying->released();
    if (parent != 0) {
        release(parent);
    }
    return 0;
}

} // namespace macx::os
