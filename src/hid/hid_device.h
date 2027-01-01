#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace glassdesk {

// Minimal overlapped Windows HID handle used by the probe. It is intentionally
// Windows-only; the rest of GlassDesk can depend on this class without pulling in
// a third-party HID abstraction for Phase 0.
//
// Thread affinity: one instance is single-threaded, including destruction.
// Reads and writes share one manual-reset completion event, so a concurrent
// write would reset the event out from under a blocked reader, and closing
// the handle while another thread has overlapped IO in flight would leave
// the kernel writing into a dead stack OVERLAPPED. Owning each channel to
// its thread (as the tracker does) satisfies this by construction.
class HidDevice {
public:
    HidDevice(const HidDevice&) = delete;
    HidDevice& operator=(const HidDevice&) = delete;
    HidDevice(HidDevice&& other) noexcept;
    HidDevice& operator=(HidDevice&& other) noexcept;
    ~HidDevice();

    static HidDevice open(const std::wstring& path);

    void writeReport(std::span<const uint8_t> report, uint32_t timeoutMs = 1000);

    // Returns true when data was read. Returns false on timeout. Protocol or OS
    // errors throw std::system_error.
    bool readReport(
        std::span<uint8_t> buffer,
        size_t& bytesRead,
        uint32_t timeoutMs);

    // True when the device only accepted read access at open time. Command
    // writes on such a handle throw with a message that names the cause,
    // rather than an undiagnosed access-denied deep in the retry loop.
    bool readOnly() const { return readOnly_; }

private:
    HidDevice() = default;
    void close() noexcept;

    void* handle_ = nullptr;
    void* event_ = nullptr;
    bool readOnly_ = false;
};

} // namespace glassdesk
