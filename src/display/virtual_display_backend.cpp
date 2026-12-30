#include "display/virtual_display_backend.h"

#include <algorithm>
#include <fstream>
#include <sstream>

#include <windows.h>

namespace glassdesk {

namespace {

bool isVirtualAdapterString(const wchar_t* deviceString) {
    // The VirtualDrivers/MttVDD device description. Match loosely so driver
    // renames do not silently disable the feature.
    return wcsstr(deviceString, L"Virtual Display") != nullptr;
}

LONG stageMode(const std::wstring& deviceName, DEVMODEW& mode) {
    return ChangeDisplaySettingsExW(
        deviceName.c_str(), &mode, nullptr, CDS_UPDATEREGISTRY | CDS_NORESET, nullptr);
}

} // namespace

std::vector<VirtualOutputInfo> VirtualDisplayBackend::enumerateOutputs() {
    std::vector<VirtualOutputInfo> outputs;
    for (int index = 0; index < 64; ++index) {
        DISPLAY_DEVICEW device{};
        device.cb = sizeof(device);
        if (!EnumDisplayDevicesW(nullptr, index, &device, 0)) {
            break;
        }
        if (!isVirtualAdapterString(device.DeviceString)) {
            continue;
        }
        VirtualOutputInfo info;
        info.deviceName = device.DeviceName;
        info.attachedToDesktop = (device.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) != 0;

        DISPLAY_DEVICEW monitor{};
        monitor.cb = sizeof(monitor);
        // Monitor presence is the plugged-in signal: the driver keeps a
        // monitor device on every configured output permanently, but Windows
        // clears its ACTIVE flag when the output leaves the desktop, so
        // requiring ACTIVE made detached virtuals impossible to re-attach.
        info.monitorConnected = EnumDisplayDevicesW(device.DeviceName, 0, &monitor, 0) != 0;

        if (info.attachedToDesktop) {
            DEVMODEW current{};
            current.dmSize = sizeof(current);
            if (EnumDisplaySettingsExW(device.DeviceName, ENUM_CURRENT_SETTINGS, &current, 0)) {
                info.desktopLeft = current.dmPosition.x;
                info.desktopTop = current.dmPosition.y;
            }
        }
        outputs.push_back(std::move(info));
    }
    return outputs;
}

bool VirtualDisplayBackend::driverAvailable() {
    const auto outputs = enumerateOutputs();
    return std::ranges::any_of(outputs, [](const VirtualOutputInfo& info) {
        return info.monitorConnected;
    });
}

bool VirtualDisplayBackend::stageAttach(const std::wstring& deviceName, uint32_t width,
    uint32_t height, uint32_t refreshHz, int32_t x, int32_t y) {
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    mode.dmPelsWidth = width;
    mode.dmPelsHeight = height;
    mode.dmDisplayFrequency = refreshHz;
    mode.dmPosition.x = x;
    mode.dmPosition.y = y;
    mode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_POSITION;
    if (refreshHz != 0) {
        mode.dmFields |= DM_DISPLAYFREQUENCY;
    }
    return stageMode(deviceName, mode) == DISP_CHANGE_SUCCESSFUL;
}

bool VirtualDisplayBackend::stageDetach(const std::wstring& deviceName) {
    // Zeroed size/position fields remove the output from the desktop.
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    mode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_POSITION;
    return stageMode(deviceName, mode) == DISP_CHANGE_SUCCESSFUL;
}

bool VirtualDisplayBackend::applyChanges() {
    return ChangeDisplaySettingsExW(nullptr, nullptr, nullptr, 0, nullptr) ==
        DISP_CHANGE_SUCCESSFUL;
}

bool VirtualDisplayBackend::attach(const std::wstring& deviceName, uint32_t width,
    uint32_t height, uint32_t refreshHz, int32_t x, int32_t y) {
    return stageAttach(deviceName, width, height, refreshHz, x, y) && applyChanges();
}

bool VirtualDisplayBackend::detach(const std::wstring& deviceName) {
    return stageDetach(deviceName) && applyChanges();
}

int32_t VirtualDisplayBackend::freeDesktopX() {
    int32_t right = 0;
    for (int index = 0; index < 64; ++index) {
        DISPLAY_DEVICEW device{};
        device.cb = sizeof(device);
        if (!EnumDisplayDevicesW(nullptr, index, &device, 0)) {
            break;
        }
        if ((device.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) == 0) {
            continue;
        }
        DEVMODEW current{};
        current.dmSize = sizeof(current);
        if (EnumDisplaySettingsExW(device.DeviceName, ENUM_CURRENT_SETTINGS, &current, 0)) {
            const int32_t outputRight = static_cast<int32_t>(current.dmPosition.x) +
                static_cast<int32_t>(current.dmPelsWidth);
            right = (std::max)(right, outputRight);
        }
    }
    return right;
}

std::wstring VirtualDisplayBackend::markerPath() {
    wchar_t* localAppData = nullptr;
    size_t length = 0;
    std::wstring base = L".";
    if (_wdupenv_s(&localAppData, &length, L"LOCALAPPDATA") == 0 && localAppData != nullptr) {
        base = localAppData;
        free(localAppData);
    }
    const std::wstring dir = base + L"\\GlassDesk";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\owned-virtual-displays.txt";
}

void VirtualDisplayBackend::markOwned(const std::wstring& deviceName) {
    auto entries = ownedOutputs();
    if (std::ranges::find(entries, deviceName) != entries.end()) {
        return;
    }
    std::wofstream file(markerPath(), std::ios::app);
    file << GetCurrentProcessId() << L" " << deviceName << L"\n";
}

void VirtualDisplayBackend::unmarkOwned(const std::wstring& deviceName) {
    std::wifstream in(markerPath());
    std::vector<std::wstring> lines;
    std::wstring line;
    while (std::getline(in, line)) {
        // Compare the parsed device field, not a substring: "\\.\DISPLAY1"
        // is a prefix of "\\.\DISPLAY10", so a substring match would erase
        // the wrong owner's marker and orphan the surviving display.
        std::wistringstream stream(line);
        uint32_t pid = 0;
        std::wstring name;
        if ((stream >> pid >> name) && name == deviceName) {
            continue;
        }
        lines.push_back(line);
    }
    in.close();
    std::wofstream out(markerPath(), std::ios::trunc);
    for (const std::wstring& kept : lines) {
        if (!kept.empty()) {
            out << kept << L"\n";
        }
    }
}

namespace {

bool processExists(uint32_t pid) {
    HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (handle == nullptr) {
        return false;
    }
    DWORD code = 0;
    const bool running = GetExitCodeProcess(handle, &code) && code == STILL_ACTIVE;
    CloseHandle(handle);
    return running;
}

} // namespace

std::vector<std::wstring> VirtualDisplayBackend::ownedOutputs() {
    std::vector<std::wstring> result;
    std::wifstream file(markerPath());
    std::wstring line;
    while (std::getline(file, line)) {
        std::wistringstream stream(line);
        uint32_t pid = 0;
        std::wstring name;
        if (stream >> pid >> name) {
            result.push_back(name);
        }
    }
    return result;
}

std::vector<std::wstring> VirtualDisplayBackend::orphanedOutputs() {
    std::vector<std::wstring> result;
    std::wifstream file(markerPath());
    std::wstring line;
    while (std::getline(file, line)) {
        std::wistringstream stream(line);
        uint32_t pid = 0;
        std::wstring name;
        if ((stream >> pid >> name) && !processExists(pid)) {
            result.push_back(name);
        }
    }
    return result;
}

} // namespace glassdesk
