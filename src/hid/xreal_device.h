#pragma once

#include "core/protocol.h"
#include "hid/hid_device.h"
#include "hid/hid_enumeration.h"

#include <optional>
#include <vector>

namespace glassdesk {

struct XrealHidTopology {
    std::vector<HidDeviceInfo> devices;
    std::optional<HidDeviceInfo> imu;
    std::optional<HidDeviceInfo> mcu;
};

XrealHidTopology findXrealAir2Pro(const std::vector<HidDeviceInfo>& devices);

class XrealMcuChannel {
public:
    explicit XrealMcuChannel(const HidDeviceInfo& info);

    McuPacket runCommand(
        uint16_t command,
        std::span<const uint8_t> data = {},
        uint32_t timeoutMs = 1000);

private:
    HidDeviceInfo info_;
    HidDevice device_;
};

class XrealImuChannel {
public:
    explicit XrealImuChannel(const HidDeviceInfo& info);

    ImuCommandPacket runCommand(
        uint8_t command,
        std::span<const uint8_t> data = {},
        uint32_t timeoutMs = 1000);

    std::vector<uint8_t> readCalibrationBlob(uint32_t timeoutMs = 1000);

    // Returns an empty span on timeout. The data stays valid until the next call.
    // A leading zero report-ID byte is removed if Windows includes one.
    std::span<const uint8_t> readReport(uint32_t timeoutMs);

private:
    void writePayload64(const std::array<uint8_t, kXrealHidPayloadSize>& payload);

    HidDeviceInfo info_;
    HidDevice device_;
    std::vector<uint8_t> reportBuffer_;
};

} // namespace glassdesk
