#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace glassdesk {

struct DisplayModeSummary {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t refreshHz = 0;
};

struct DxgiOutputInfo {
    std::wstring deviceName;
    bool attachedToDesktop = false;
    int32_t desktopLeft = 0;
    int32_t desktopTop = 0;
    int32_t desktopRight = 0;
    int32_t desktopBottom = 0;

    std::wstring win32AdapterString;
    std::wstring monitorString;
    std::wstring monitorDeviceId;

    uint32_t currentWidth = 0;
    uint32_t currentHeight = 0;
    uint32_t currentRefreshHz = 0;
    std::vector<uint32_t> refreshRatesAtCurrentResolution;
    std::vector<DisplayModeSummary> uniqueModes;

    bool suspectedXrealAir = false;
};

struct DxgiAdapterInfo {
    uint32_t index = 0;
    std::wstring description;
    uint32_t vendorId = 0;
    uint32_t deviceId = 0;
    uint64_t dedicatedVideoMemoryBytes = 0;
    uint64_t dedicatedSystemMemoryBytes = 0;
    uint64_t sharedSystemMemoryBytes = 0;
    int64_t luid = 0;
    std::vector<DxgiOutputInfo> outputs;
};

struct DxgiTopology {
    std::vector<DxgiAdapterInfo> adapters;
};

// Enumerates adapter/output topology. fullModes adds the expensive
// per-output mode scan (tens of milliseconds each) that only diagnostics
// consume; pass false on any latency-sensitive path.
DxgiTopology enumerateDxgiTopology(bool fullModes = false);

} // namespace glassdesk
