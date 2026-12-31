#pragma once

// System-tray presence: the persistent indicator that GlassDesk is alive,
// and the product's primary control surface. Plain Win32, no dependencies.
// The tray posts a private message to the compositor window on mouse events;
// the window procedure forwards right-clicks to showMenu(), and menu command
// identifiers below travel as ordinary WM_COMMAND messages.

#include <cmath>
#include <cstdint>
#include <string>

#include <windows.h>
#include <shellapi.h>

namespace glassdesk {

// Menu command identifiers, delivered as WM_COMMAND wParam.
inline constexpr uint32_t kCmdRecenter = 1001;
inline constexpr uint32_t kCmdQuit = 1002;
inline constexpr uint32_t kCmdVirtualCountBase = 1010; // +count (0..3)
inline constexpr uint32_t kCmdStartWithWindows = 1020;
inline constexpr uint32_t kCmdInstallDriver = 1030;
inline constexpr uint32_t kCmdWallDistanceBase = 1040; // +0 near, +1 default, +2 far
inline constexpr uint32_t kCmdKeepVirtuals = 1050;

// Private window message for tray mouse events.
inline constexpr UINT kTrayMessage = WM_APP + 1;

class TrayIcon {
public:
    TrayIcon() = default;
    TrayIcon(const TrayIcon&) = delete;
    TrayIcon& operator=(const TrayIcon&) = delete;

    // Adds the icon. Returns false when tray creation fails; the compositor
    // can run fine without a tray, so this is not fatal.
    bool create(HWND hwnd, HICON icon, const std::wstring& tooltip) {
        remove();
        NOTIFYICONDATAW data{};
        data.cbSize = sizeof(data);
        data.hWnd = hwnd;
        data.uID = 1;
        data.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
        data.uCallbackMessage = kTrayMessage;
        data.hIcon = icon;
        wcsncpy_s(data.szTip, tooltip.c_str(), _TRUNCATE);
        if (!Shell_NotifyIconW(NIM_ADD, &data)) {
            return false;
        }
        // Vista+ behavior: mouse events arrive as the callback message with
        // the event in lParam, instead of the legacy versioning scheme.
        data.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &data);
        hwnd_ = hwnd;
        added_ = true;
        return true;
    }

    void remove() {
        if (added_) {
            NOTIFYICONDATAW data{};
            data.cbSize = sizeof(data);
            data.hWnd = hwnd_;
            data.uID = 1;
            Shell_NotifyIconW(NIM_DELETE, &data);
            added_ = false;
        }
    }

    // Glasses connection state: the tray is the persistent indicator, so
    // the icon and tooltip always reflect whether the workspace is live.
    void setStatus(HICON icon, const std::wstring& tooltip) {
        if (!added_) {
            return;
        }
        NOTIFYICONDATAW data{};
        data.cbSize = sizeof(data);
        data.hWnd = hwnd_;
        data.uID = 1;
        data.uFlags = NIF_ICON | NIF_TIP;
        data.hIcon = icon;
        wcsncpy_s(data.szTip, tooltip.c_str(), _TRUNCATE);
        Shell_NotifyIconW(NIM_MODIFY, &data);
    }

    void setTooltip(const std::wstring& tooltip) {
        if (!added_) {
            return;
        }
        NOTIFYICONDATAW data{};
        data.cbSize = sizeof(data);
        data.hWnd = hwnd_;
        data.uID = 1;
        data.uFlags = NIF_TIP;
        wcsncpy_s(data.szTip, tooltip.c_str(), _TRUNCATE);
        Shell_NotifyIconW(NIM_MODIFY, &data);
    }

    // Balloon/toast notification. Used sparingly: first-run guidance only.
    void showNotification(const std::wstring& title, const std::wstring& text) {
        if (!added_) {
            return;
        }
        NOTIFYICONDATAW data{};
        data.cbSize = sizeof(data);
        data.hWnd = hwnd_;
        data.uID = 1;
        data.uFlags = NIF_INFO;
        wcsncpy_s(data.szInfoTitle, title.c_str(), _TRUNCATE);
        wcsncpy_s(data.szInfo, text.c_str(), _TRUNCATE);
        data.dwInfoFlags = NIIF_INFO;
        Shell_NotifyIconW(NIM_MODIFY, &data);
    }

    ~TrayIcon() {
        remove();
    }

    // Builds and shows the context menu at the cursor. Must be called in
    // response to the tray right-click event on the window's thread.
    // virtualCount: checked radio entry. startWithWindows: checked toggle.
    // keepVirtualsWhenUnplugged: checked toggle inside the virtual submenu.
    void showMenu(uint32_t virtualCount, bool startWithWindows, float wallDistanceMeters,
                  bool keepVirtualsWhenUnplugged) {
        HMENU menu = CreatePopupMenu();
        AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, L"GlassDesk");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, kCmdRecenter, L"Recenter view\tCtrl+Win+Home");
        HMENU virtualMenu = CreatePopupMenu();
        for (uint32_t count = 0; count <= 3; ++count) {
            wchar_t label[64];
            if (count == 0) {
                wcsncpy_s(label, L"Off (mirrored single display)", _TRUNCATE);
            } else {
                swprintf(label, 64, L"%u virtual monitor%ls", count, count == 1 ? L"" : L"s");
            }
            AppendMenuW(virtualMenu, MF_STRING | (count == virtualCount ? MF_CHECKED : 0),
                kCmdVirtualCountBase + count, label);
        }
        AppendMenuW(virtualMenu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(virtualMenu, MF_STRING | (keepVirtualsWhenUnplugged ? MF_CHECKED : 0),
            kCmdKeepVirtuals, L"Keep attached when unplugged");
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(virtualMenu), L"Virtual monitors");
        HMENU wallMenu = CreatePopupMenu();
        const struct {
            float meters;
            const wchar_t* label;
        } distances[] = {
            {1.6f, L"Near (larger panels)"},
            {2.2f, L"Default\tCtrl+Win+Del"},
            {2.8f, L"Far (smaller panels)"},
        };
        for (uint32_t i = 0; i < 3; ++i) {
            const bool current = std::fabs(wallDistanceMeters - distances[i].meters) < 0.05f;
            AppendMenuW(wallMenu, MF_STRING | (current ? MF_CHECKED : 0),
                kCmdWallDistanceBase + i, distances[i].label);
        }
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(wallMenu), L"Wall size\tCtrl+Win PgUp/PgDn");
        AppendMenuW(menu, MF_STRING | (startWithWindows ? MF_CHECKED : 0),
            kCmdStartWithWindows, L"Start with Windows");
        AppendMenuW(menu, MF_STRING, kCmdInstallDriver,
            L"Install / repair virtual display driver...");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, kCmdQuit, L"Quit GlassDesk\tCtrl+Win+Esc");

        POINT cursor{};
        GetCursorPos(&cursor);
        // Required focus dance: without foregrounding first, the menu does
        // not dismiss when the user clicks elsewhere.
        SetForegroundWindow(hwnd_);
        TrackPopupMenu(menu, TPM_RIGHTBUTTON, cursor.x, cursor.y, 0, hwnd_, nullptr);
        PostMessageW(hwnd_, WM_NULL, 0, 0);
        DestroyMenu(menu);
    }

private:
    HWND hwnd_ = nullptr;
    bool added_ = false;
};

} // namespace glassdesk
