#pragma once
#include "hos.h"
#include "ipc_svc.h"
#include <cstdint>
#include <cstring>

extern "C" int guest_range_committed(uint64_t address, uint64_t size);
extern "C" void *guest_ptr(uint64_t address);

namespace hos {
// Adapter for the desktop port's process-local socket pairs and wake events.
struct SarLocalRequest {
    struct Buffer { uintptr_t addr; uint64_t size; };
    IpcCall& call;
    uint32_t cmd;
    size_t in_size;
    explicit SarLocalRequest(IpcCall& value) : call(value), cmd(value.cmd), in_size(value.in_n) {}

    template<class T> T arg(size_t offset) const {
        T value{};
        if (call.in && offset <= in_size && sizeof(T) <= in_size - offset)
            std::memcpy(&value, call.in + offset, sizeof(T));
        return value;
    }
    template<class T> void push(T value) {
        if (call.raw_n > sizeof call.raw || sizeof(T) > sizeof call.raw - call.raw_n) return;
        std::memcpy(call.raw + call.raw_n, &value, sizeof(T));
        call.raw_n += sizeof(T);
    }
    static Buffer checked(uint64_t addr, uint64_t size) {
        return addr && size && guest_range_committed(addr, size)
            ? Buffer{reinterpret_cast<uintptr_t>(guest_ptr(addr)), size} : Buffer{};
    }
    Buffer in_buf() const {
        return call.a_addr ? checked(call.a_addr, call.a_sz) : checked(call.x_addr, call.x_sz);
    }
    Buffer out_buf() const {
        return call.b_addr ? checked(call.b_addr, call.b_sz) : checked(call.c_addr, call.c_sz);
    }
};
} // namespace hos
