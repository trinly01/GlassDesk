#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace glassdesk {

// Minimal overlapped Windows HID handle used by the probe. It is intentionally
// Windows-only; the rest of GlassDesk can depend on this class without pulling in
// a third-party HID abstraction for Phase 0.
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

private:
    HidDevice() = default;
    void close() noexcept;

    void* handle_ = nullptr;
    void* event_ = nullptr;
};

} // namespace glassdesk
