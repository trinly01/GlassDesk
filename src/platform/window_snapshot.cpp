#include "platform/window_snapshot.h"

#include <algorithm>
#include <cwchar>

namespace glassdesk {
namespace {

// A virtual output with its current desktop rect; sorted by left edge, the
// ordinal is the output's spatial identity within the workspace.
struct OutputSlot {
    std::wstring deviceName;
    RECT rect{};
};

std::vector<OutputSlot> outputSlots(const std::vector<std::wstring>& deviceNames) {
    std::vector<OutputSlot> slots;
    for (const std::wstring& name : deviceNames) {
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        if (!EnumDisplaySettingsExW(name.c_str(), ENUM_CURRENT_SETTINGS, &mode, 0)) {
            continue;
        }
        slots.push_back({name, {mode.dmPosition.x, mode.dmPosition.y,
            mode.dmPosition.x + static_cast<int>(mode.dmPelsWidth),
            mode.dmPosition.y + static_cast<int>(mode.dmPelsHeight)}});
    }
    std::ranges::sort(slots, [](const OutputSlot& a, const OutputSlot& b) {
        return a.rect.left < b.rect.left;
    });
    return slots;
}

struct CaptureContext {
    const std::vector<OutputSlot>* slots;
    WorkspaceSnapshot* snapshot;
};

BOOL CALLBACK captureWindowProc(HWND hwnd, LPARAM param) {
    auto* context = reinterpret_cast<CaptureContext*>(param);
    const HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(monitor, &info)) {
        return TRUE;
    }
    int ordinal = -1;
    for (size_t i = 0; i < context->slots->size(); ++i) {
        if (wcscmp((*context->slots)[i].deviceName.c_str(), info.szDevice) == 0) {
            ordinal = static_cast<int>(i);
            break;
        }
    }
    if (ordinal < 0) {
        return TRUE;  // lives on a physical output or off-desktop
    }
    WINDOWPLACEMENT placement{sizeof(WINDOWPLACEMENT)};
    if (!GetWindowPlacement(hwnd, &placement)) {
        return TRUE;
    }
    DWORD processId = 0;
    GetWindowThreadProcessId(hwnd, &processId);
    VirtualWindowPlacement record;
    record.hwnd = hwnd;
    record.processId = processId;
    record.monitorOrdinal = ordinal;
    record.placement = placement;
    record.normalRelative = {
        placement.rcNormalPosition.left - info.rcMonitor.left,
        placement.rcNormalPosition.top - info.rcMonitor.top,
        placement.rcNormalPosition.right - info.rcMonitor.left,
        placement.rcNormalPosition.bottom - info.rcMonitor.top,
    };
    context->snapshot->windows.push_back(record);
    return TRUE;
}

} // namespace

WorkspaceSnapshot captureWorkspaceSnapshot(const std::vector<std::wstring>& virtualDeviceNames) {
    WorkspaceSnapshot snapshot;
    const std::vector<OutputSlot> slots = outputSlots(virtualDeviceNames);
    for (const OutputSlot& slot : slots) {
        snapshot.outputs.push_back({slot.deviceName, slot.rect});
    }
    CaptureContext context{&slots, &snapshot};
    EnumWindows(captureWindowProc, reinterpret_cast<LPARAM>(&context));
    return snapshot;
}

RestoreOutcome restoreWorkspaceSnapshot(const WorkspaceSnapshot& snapshot,
                                        const std::vector<std::wstring>& currentVirtualNames) {
    RestoreOutcome outcome;
    const std::vector<OutputSlot> slots = outputSlots(currentVirtualNames);
    for (const VirtualWindowPlacement& record : snapshot.windows) {
        DWORD processId = 0;
        GetWindowThreadProcessId(record.hwnd, &processId);
        const bool alive = IsWindow(record.hwnd) && processId == record.processId;
        const bool hasTarget = record.monitorOrdinal >= 0 &&
            record.monitorOrdinal < static_cast<int>(slots.size());
        if (!alive || !hasTarget) {
            ++outcome.skipped;
            continue;
        }
        const RECT& target = slots[record.monitorOrdinal].rect;
        WINDOWPLACEMENT placement = record.placement;
        placement.rcNormalPosition = {
            target.left + record.normalRelative.left,
            target.top + record.normalRelative.top,
            target.left + record.normalRelative.right,
            target.top + record.normalRelative.bottom,
        };
        // SetWindowPlacement silently refuses higher-integrity windows;
        // they stay wherever Windows' reflow left them and count as skipped.
        if (SetWindowPlacement(record.hwnd, &placement)) {
            ++outcome.restored;
        } else {
            ++outcome.skipped;
        }
    }
    return outcome;
}

} // namespace glassdesk
