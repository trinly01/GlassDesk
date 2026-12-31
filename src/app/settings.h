#pragma once

// Persistent user settings: a flat key=value file in the GlassDesk data
// directory. Deliberately trivial - hand-editable, diffable, no schema.
// Start-with-Windows is not stored here: the Run key is the source of truth
// for that preference, so the menu checkbox can never disagree with reality.

#include <cstdint>
#include <fstream>
#include <string>

#include <windows.h>

namespace glassdesk {

struct AppSettings {
    // How many virtual displays GlassDesk manages in workspace mode.
    uint32_t virtualCount = 3;
    // Eye-to-wall distance in meters: the zoom control. Smaller means bigger
    // panels; the angular layout keeps the wall coherent at any distance.
    float wallDistanceMeters = 2.2f;
    // One-shot: the driver-install guidance notification has been shown.
    bool driverPromptShown = false;
    // One-shot: the display-scaling readability guidance has been shown.
    bool scalingPromptShown = false;
    // Keep virtual monitors in the desktop while the glasses are away.
    // Off by default: invisible outputs strand windows and the cursor, so
    // the workspace unwinds on unplug and restores on replug instead.
    bool keepVirtualsWhenUnplugged = false;
};

inline std::wstring settingsDirectory() {
    wchar_t* base = nullptr;
    size_t length = 0;
    std::wstring dir = L".";
    if (_wdupenv_s(&base, &length, L"LOCALAPPDATA") == 0 && base != nullptr) {
        dir = base;
        free(base);
    }
    dir += L"\\GlassDesk";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

inline std::wstring settingsPath() {
    return settingsDirectory() + L"\\settings.ini";
}

inline AppSettings loadSettings() {
    AppSettings settings;
    std::ifstream file(settingsPath());
    std::string line;
    while (std::getline(file, line)) {
        const size_t eq = line.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        const std::string key = line.substr(0, eq);
        const std::string value = line.substr(eq + 1);
        if (key == "virtualCount") {
            settings.virtualCount = static_cast<uint32_t>(std::strtoul(value.c_str(), nullptr, 10));
        } else if (key == "wallDistance") {
            settings.wallDistanceMeters = static_cast<float>(std::atof(value.c_str()));
        } else if (key == "driverPromptShown") {
            settings.driverPromptShown = value == "1";
        } else if (key == "scalingPromptShown") {
            settings.scalingPromptShown = value == "1";
        } else if (key == "keepVirtualsUnplugged") {
            settings.keepVirtualsWhenUnplugged = value == "1";
        }
    }
    return settings;
}

inline void saveSettings(const AppSettings& settings) {
    // Written from the tray thread while the render thread may be reading
    // (the unplug-time guard reads this file): a truncated in-place write
    // can be observed half-written. Write a sibling temp file and rename
    // over the original; same-volume renames are atomic on Windows. The
    // temp name carries the thread id because two writers (tray commands
    // and render-loop saves) must never interleave into one temp file,
    // and the rename only happens once the write is verified complete.
    const std::wstring path = settingsPath();
    const std::wstring tempPath =
        path + L"." + std::to_wstring(GetCurrentThreadId()) + L".tmp";
    bool written = false;
    {
        std::ofstream file(tempPath, std::ios::trunc);
        file << "virtualCount=" << settings.virtualCount << "\n";
        file << "wallDistance=" << settings.wallDistanceMeters << "\n";
        file << "driverPromptShown=" << (settings.driverPromptShown ? 1 : 0) << "\n";
        file << "scalingPromptShown=" << (settings.scalingPromptShown ? 1 : 0) << "\n";
        file << "keepVirtualsUnplugged=" << (settings.keepVirtualsWhenUnplugged ? 1 : 0) << "\n";
        file.flush();
        written = file.good();
    }
    if (written) {
        MoveFileExW(tempPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
    } else {
        DeleteFileW(tempPath.c_str());
    }
}

// Start-with-Windows: presence of the Run key entry is the setting.
inline constexpr wchar_t kRunKeyPath[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
inline constexpr wchar_t kRunValueName[] = L"GlassDesk";

inline bool startWithWindowsEnabled() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKeyPath, 0, KEY_READ, &key) != ERROR_SUCCESS) {
        return false;
    }
    const LONG result = RegQueryValueExW(key, kRunValueName, nullptr, nullptr, nullptr, nullptr);
    RegCloseKey(key);
    return result == ERROR_SUCCESS;
}

inline void setStartWithWindows(bool enabled, const std::wstring& exePath) {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKeyPath, 0, KEY_WRITE, &key) != ERROR_SUCCESS) {
        return;
    }
    if (enabled) {
        const std::wstring value = L"\"" + exePath + L"\"";
        RegSetValueExW(key, kRunValueName, 0, REG_SZ,
            reinterpret_cast<const BYTE*>(value.c_str()),
            static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteValueW(key, kRunValueName);
    }
    RegCloseKey(key);
}

} // namespace glassdesk
