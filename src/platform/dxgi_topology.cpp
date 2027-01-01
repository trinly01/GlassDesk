#include "platform/dxgi_topology.h"

#include <algorithm>
#include <cwctype>
#include <set>
#include <tuple>
#include <unordered_map>
#include <utility>

#include <windows.h>
#include <dxgi.h>
#include <wrl.h>

namespace glassdesk {
namespace {

using Microsoft::WRL::ComPtr;

std::wstring lowercase(std::wstring value) {
    std::transform(value.begin(), value.end(), value.begin(), [](wchar_t ch) {
        return static_cast<wchar_t>(std::towlower(ch));
    });
    return value;
}

struct Win32DisplayInfo {
    std::wstring deviceName;
    std::wstring adapterString;
    std::wstring monitorString;
    std::wstring monitorDeviceId;
    DWORD stateFlags = 0;
};

std::unordered_map<std::wstring, Win32DisplayInfo> enumerateWin32Displays() {
    std::unordered_map<std::wstring, Win32DisplayInfo> result;
    DISPLAY_DEVICEW adapter{};
    adapter.cb = sizeof(adapter);

    for (DWORD adapterIndex = 0;
         EnumDisplayDevicesW(nullptr, adapterIndex, &adapter, 0);
         ++adapterIndex) {
        Win32DisplayInfo info;
        info.deviceName = adapter.DeviceName;
        info.adapterString = adapter.DeviceString;
        info.stateFlags = adapter.StateFlags;

        DISPLAY_DEVICEW monitor{};
        monitor.cb = sizeof(monitor);
        if (EnumDisplayDevicesW(adapter.DeviceName, 0, &monitor, 0)) {
            info.monitorString = monitor.DeviceString;
            info.monitorDeviceId = monitor.DeviceID;
        }
        result[lowercase(info.deviceName)] = info;
    }
    return result;
}

void fillCurrentMode(const std::wstring& deviceName, DxgiOutputInfo& output) {
    DEVMODEW current{};
    current.dmSize = sizeof(current);
    if (EnumDisplaySettingsExW(deviceName.c_str(), ENUM_CURRENT_SETTINGS, &current, 0)) {
        output.currentWidth = current.dmPelsWidth;
        output.currentHeight = current.dmPelsHeight;
        output.currentRefreshHz = current.dmDisplayFrequency;
    }
}

// The full per-output mode scan is tens of milliseconds of registry I/O per
// output and only the probe consumes it; the compositor asks for current
// mode only.
void fillDisplayModes(const std::wstring& deviceName, DxgiOutputInfo& output) {
    std::set<std::tuple<uint32_t, uint32_t, uint32_t>> uniqueModeSet;
    std::set<uint32_t> refreshSet;
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    for (DWORD modeIndex = 0;
         EnumDisplaySettingsExW(deviceName.c_str(), modeIndex, &mode, 0);
         ++modeIndex) {
        uniqueModeSet.emplace(mode.dmPelsWidth, mode.dmPelsHeight, mode.dmDisplayFrequency);
        if (output.currentWidth == mode.dmPelsWidth &&
            output.currentHeight == mode.dmPelsHeight) {
            refreshSet.insert(mode.dmDisplayFrequency);
        }
    }

    output.refreshRatesAtCurrentResolution.assign(refreshSet.begin(), refreshSet.end());
    output.uniqueModes.reserve(uniqueModeSet.size());
    for (const auto& [width, height, refresh] : uniqueModeSet) {
        output.uniqueModes.push_back({width, height, refresh});
    }
    std::sort(output.uniqueModes.begin(), output.uniqueModes.end(), [](const auto& left, const auto& right) {
        const uint64_t leftPixels = static_cast<uint64_t>(left.width) * left.height;
        const uint64_t rightPixels = static_cast<uint64_t>(right.width) * right.height;
        if (leftPixels != rightPixels) {
            return leftPixels > rightPixels;
        }
        return left.refreshHz > right.refreshHz;
    });
}

bool looksLikeXrealMonitor(const DxgiOutputInfo& output) {
    const std::wstring combined = lowercase(
        output.monitorString + L"|" + output.monitorDeviceId + L"|" + output.win32AdapterString);
    return combined.find(L"xreal") != std::wstring::npos ||
           combined.find(L"air 2 pro") != std::wstring::npos ||
           combined.find(L"air2 pro") != std::wstring::npos ||
           // XREAL Air-series EDID vendor/product IDs documented by the Linux DRM
           // non-desktop quirk: MRG3132 (Air) and MRG3135 (Air 2 Pro).
           combined.find(L"mrg3132") != std::wstring::npos ||
           combined.find(L"mrg3135") != std::wstring::npos;
}

} // namespace

DxgiTopology enumerateDxgiTopology(bool fullModes) {
    DxgiTopology topology;
    const auto win32Displays = enumerateWin32Displays();

    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        return topology;
    }

    for (UINT adapterIndex = 0;; ++adapterIndex) {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(adapterIndex, &adapter) == DXGI_ERROR_NOT_FOUND) {
            break;
        }

        DXGI_ADAPTER_DESC1 adapterDesc{};
        if (FAILED(adapter->GetDesc1(&adapterDesc))) {
            continue;
        }

        DxgiAdapterInfo adapterInfo;
        adapterInfo.index = adapterIndex;
        adapterInfo.description = adapterDesc.Description;
        adapterInfo.vendorId = adapterDesc.VendorId;
        adapterInfo.deviceId = adapterDesc.DeviceId;
        adapterInfo.dedicatedVideoMemoryBytes = adapterDesc.DedicatedVideoMemory;
        adapterInfo.dedicatedSystemMemoryBytes = adapterDesc.DedicatedSystemMemory;
        adapterInfo.sharedSystemMemoryBytes = adapterDesc.SharedSystemMemory;
        adapterInfo.luid =
            (static_cast<int64_t>(adapterDesc.AdapterLuid.HighPart) << 32) |
            static_cast<uint32_t>(adapterDesc.AdapterLuid.LowPart);

        for (UINT outputIndex = 0;; ++outputIndex) {
            ComPtr<IDXGIOutput> outputObject;
            if (adapter->EnumOutputs(outputIndex, &outputObject) == DXGI_ERROR_NOT_FOUND) {
                break;
            }

            DXGI_OUTPUT_DESC outputDesc{};
            if (FAILED(outputObject->GetDesc(&outputDesc))) {
                continue;
            }

            DxgiOutputInfo output;
            output.deviceName = outputDesc.DeviceName;
            output.attachedToDesktop = outputDesc.AttachedToDesktop != FALSE;
            output.desktopLeft = outputDesc.DesktopCoordinates.left;
            output.desktopTop = outputDesc.DesktopCoordinates.top;
            output.desktopRight = outputDesc.DesktopCoordinates.right;
            output.desktopBottom = outputDesc.DesktopCoordinates.bottom;

            const auto displayIt = win32Displays.find(lowercase(output.deviceName));
            if (displayIt != win32Displays.end()) {
                output.win32AdapterString = displayIt->second.adapterString;
                output.monitorString = displayIt->second.monitorString;
                output.monitorDeviceId = displayIt->second.monitorDeviceId;
            }
            fillCurrentMode(output.deviceName, output);
            if (fullModes) {
                fillDisplayModes(output.deviceName, output);
            }
            output.suspectedXrealAir = looksLikeXrealMonitor(output);
            adapterInfo.outputs.push_back(std::move(output));
        }

        topology.adapters.push_back(std::move(adapterInfo));
    }

    return topology;
}

} // namespace glassdesk
