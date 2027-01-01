#include "display/virtual_display_backend.h"

#include <algorithm>
#include <cwctype>
#include <fstream>
#include <iostream>
#include <sstream>

#include <windows.h>

namespace glassdesk {

namespace {

bool isVirtualAdapter(const DISPLAY_DEVICEW& device) {
    // Identity comes from the hardware ID in the device instance path
    // (ROOT\MTTVDD\...), not the adapter description: "Virtual Display" as
    // a substring also matches Parsec and other third-party virtual display
    // drivers, and adopting or detaching another product's monitor is
    // destructive. The MttVDD inf registers both Root\MttVDD and MttVDD.
    wchar_t id[256];
    wcsncpy_s(id, device.DeviceID, _TRUNCATE);
    _wcsupr_s(id);
    return wcsstr(id, L"MTTVDD") != nullptr;
}

LONG stageMode(const std::wstring& deviceName, DEVMODEW& mode) {
    return ChangeDisplaySettingsExW(
        deviceName.c_str(), &mode, nullptr, CDS_UPDATEREGISTRY | CDS_NORESET, nullptr);
}


// PID plus creation-time identity. A bare PID cannot tell a recycled
// process slot from the original owner: the PID of a long-dead GlassDesk
// belongs to some unrelated process within days of uptime, and treating
// that process as the owner strands the orphaned display forever.
// Creation time is only checked when the marker carries one - legacy
// two-field markers degrade to the old PID-only test rather than being
// dropped as unparseable.
bool processExists(uint32_t pid, uint64_t creationTicks) {
    HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (handle == nullptr) {
        return false;
    }
    DWORD code = 0;
    bool running = GetExitCodeProcess(handle, &code) && code == STILL_ACTIVE;
    if (running && creationTicks != 0) {
        FILETIME creation{}, exit{}, kernel{}, user{};
        if (GetProcessTimes(handle, &creation, &exit, &kernel, &user)) {
            const uint64_t actual =
                (static_cast<uint64_t>(creation.dwHighDateTime) << 32) | creation.dwLowDateTime;
            running = actual == creationTicks;
        }
    }
    CloseHandle(handle);
    return running;
}

// One marker line: pid, optional creation ticks, device name. Legacy lines
// have no tick field; device names never contain whitespace either way.
struct MarkerEntry {
    uint32_t pid = 0;
    uint64_t creationTicks = 0;
    std::wstring name;
};

bool parseMarkerLine(const std::wstring& line, MarkerEntry& entry) {
    std::wistringstream stream(line);
    std::wstring second, third;
    if (!(stream >> entry.pid >> second)) {
        return false;
    }
    if (!(stream >> third)) {
        // Legacy form: pid name.
        entry.name = second;
        return true;
    }
    entry.creationTicks = 0;
    try {
        size_t consumed = 0;
        entry.creationTicks = std::stoull(second, &consumed);
        // Partial parses are corruption, not data: "12abc" must not yield
        // a bogus creation time that condemns a live owner as dead.
        if (consumed != second.size() || second.empty() || !iswdigit(second[0])) {
            return false;
        }
    } catch (...) {
        return false;
    }
    entry.name = third;
    return true;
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
        if (!isVirtualAdapter(device)) {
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

namespace {

// Creation time of the calling process as 100ns ticks: written into every
// ownership marker so a dead owner's recycled PID cannot keep a genuinely
// orphaned display claimed forever, nor a live foreign process condemned.
uint64_t selfCreationTicks() {
    FILETIME creation{}, exit{}, kernel{}, user{};
    if (!GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user)) {
        return 0;
    }
    return (static_cast<uint64_t>(creation.dwHighDateTime) << 32) | creation.dwLowDateTime;
}

} // namespace

void VirtualDisplayBackend::markOwned(const std::wstring& deviceName) {
    auto entries = ownedOutputs();
    if (std::ranges::find(entries, deviceName) != entries.end()) {
        return;
    }
    std::wofstream file(markerPath(), std::ios::app);
    file << GetCurrentProcessId() << L" " << selfCreationTicks() << L" " << deviceName << L"\n";
    // A failed write leaves an attached display with no durable ownership:
    // a hard crash then strands it beyond the reach of both sweeps. Loud,
    // because the failure is otherwise invisible until exactly that crash.
    if (!file) {
        std::wcerr << L"warning: ownership marker write failed for " << deviceName << L"\n";
    }
}

void VirtualDisplayBackend::unmarkOwned(const std::wstring& deviceName) {
    std::wifstream in(markerPath());
    std::vector<std::wstring> lines;
    std::wstring line;
    while (std::getline(in, line)) {
        // Compare the parsed device field, not a substring: "\\.\DISPLAY1"
        // is a prefix of "\\.\DISPLAY10", so a substring match would erase
        // the wrong owner's marker and orphan the surviving display.
        MarkerEntry entry;
        if (parseMarkerLine(line, entry) && entry.name == deviceName) {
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


std::vector<std::wstring> VirtualDisplayBackend::ownedOutputs() {
    std::vector<std::wstring> result;
    std::wifstream file(markerPath());
    std::wstring line;
    while (std::getline(file, line)) {
        MarkerEntry entry;
        if (parseMarkerLine(line, entry)) {
            result.push_back(entry.name);
        }
    }
    return result;
}

std::vector<std::wstring> VirtualDisplayBackend::orphanedOutputs() {
    std::vector<std::wstring> result;
    std::wifstream file(markerPath());
    std::wstring line;
    while (std::getline(file, line)) {
        MarkerEntry entry;
        if (parseMarkerLine(line, entry) &&
            !processExists(entry.pid, entry.creationTicks)) {
            result.push_back(entry.name);
        }
    }
    return result;
}

} // namespace glassdesk
