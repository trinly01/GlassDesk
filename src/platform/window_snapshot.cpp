#include "platform/window_snapshot.h"

#include <algorithm>
#include <cstdlib>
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
        if (a.rect.left != b.rect.left) {
            return a.rect.left < b.rect.left;
        }
        return a.rect.top < b.rect.top;
    });
    return slots;
}

// WINDOWPLACEMENT.rcNormalPosition is in workspace coordinates, not screen
// coordinates: (0,0) is the primary monitor's work-area origin, which
// differs from the screen origin whenever the primary is not at (0,0) or
// the taskbar sits on its top/left edge. Re-read at each use: the taskbar
// can move between capture and restore.
POINT workspaceOrigin() {
    RECT workArea{};
    if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0)) {
        return {0, 0};
    }
    return {workArea.left, workArea.top};
}

struct CaptureContext {
    const std::vector<OutputSlot>* slots;
    WorkspaceSnapshot* snapshot;
    POINT wsOrigin;
};

BOOL CALLBACK captureWindowProc(HWND hwnd, LPARAM param) {
    auto* context = reinterpret_cast<CaptureContext*>(param);
    // Skip windows that are not user-facing workspaces: invisible helpers,
    // owned tool windows, and tool windows outright - the latter also use a
    // different rcNormalPosition coordinate space, which would corrupt them.
    if (!IsWindowVisible(hwnd) || GetWindow(hwnd, GW_OWNER) != nullptr) {
        return TRUE;
    }
    if ((GetWindowLongW(hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) != 0) {
        return TRUE;
    }
    WINDOWPLACEMENT placement{sizeof(WINDOWPLACEMENT)};
    if (!GetWindowPlacement(hwnd, &placement)) {
        return TRUE;
    }
    // Workspace -> screen conversion before any monitor math.
    const RECT normalScreen = {
        placement.rcNormalPosition.left + context->wsOrigin.x,
        placement.rcNormalPosition.top + context->wsOrigin.y,
        placement.rcNormalPosition.right + context->wsOrigin.x,
        placement.rcNormalPosition.bottom + context->wsOrigin.y,
    };
    // Minimized windows report MonitorFromWindow at the icon position, not
    // at the restored rect; anchor the lookup at the normal position instead.
    const HMONITOR monitor = IsIconic(hwnd)
        ? MonitorFromRect(&normalScreen, MONITOR_DEFAULTTONEAREST)
        : MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(monitor, &info)) {
        return TRUE;
    }
    int ordinal = -1;
    RECT monitorRect{};
    for (size_t i = 0; i < context->slots->size(); ++i) {
        if (wcscmp((*context->slots)[i].deviceName.c_str(), info.szDevice) == 0) {
            ordinal = static_cast<int>(i);
            monitorRect = (*context->slots)[i].rect;
            break;
        }
    }
    if (ordinal < 0) {
        return TRUE;  // lives on a physical output or off-desktop
    }
    DWORD processId = 0;
    GetWindowThreadProcessId(hwnd, &processId);
    VirtualWindowPlacement record;
    record.hwnd = hwnd;
    record.processId = processId;
    record.monitorOrdinal = ordinal;
    record.placement = placement;
    record.normalRelative = {
        normalScreen.left - monitorRect.left,
        normalScreen.top - monitorRect.top,
        normalScreen.right - monitorRect.left,
        normalScreen.bottom - monitorRect.top,
    };
    context->snapshot->windows.push_back(record);
    return TRUE;
}

// The slot whose rect is nearest to the capture-time monitor rect, within a
// sanity bound: identity follows position, so device-name churn and slot
// displacement cannot misplace windows - a drifted topology skips instead.
// Returns -1 when nothing is close enough.
int nearestSlot(const std::vector<OutputSlot>& slots, const RECT& captureRect) {
    int best = -1;
    long bestDistance = 1920;  // sanity bound: one panel width
    for (size_t i = 0; i < slots.size(); ++i) {
        const long distance = std::labs(slots[i].rect.left - captureRect.left) +
            std::labs(slots[i].rect.top - captureRect.top);
        if (distance < bestDistance) {
            bestDistance = distance;
            best = static_cast<int>(i);
        }
    }
    return best;
}

} // namespace

WorkspaceSnapshot captureWorkspaceSnapshot(const std::vector<std::wstring>& virtualDeviceNames) {
    WorkspaceSnapshot snapshot;
    const std::vector<OutputSlot> slots = outputSlots(virtualDeviceNames);
    for (const OutputSlot& slot : slots) {
        snapshot.outputs.push_back({slot.deviceName, slot.rect});
    }
    CaptureContext context{&slots, &snapshot, workspaceOrigin()};
    EnumWindows(captureWindowProc, reinterpret_cast<LPARAM>(&context));
    return snapshot;
}

RestoreOutcome restoreWorkspaceSnapshot(const WorkspaceSnapshot& snapshot,
                                        const std::vector<std::wstring>& currentVirtualNames) {
    RestoreOutcome outcome;
    const std::vector<OutputSlot> slots = outputSlots(currentVirtualNames);
    const POINT wsOrigin = workspaceOrigin();
    for (const VirtualWindowPlacement& record : snapshot.windows) {
        DWORD processId = 0;
        GetWindowThreadProcessId(record.hwnd, &processId);
        const bool alive = IsWindow(record.hwnd) && processId == record.processId;
        const bool hasTarget = record.monitorOrdinal >= 0 &&
            record.monitorOrdinal < static_cast<int>(snapshot.outputs.size());
        if (!alive || !hasTarget) {
            ++outcome.skipped;
            continue;
        }
        const int slotIndex = nearestSlot(slots, snapshot.outputs[record.monitorOrdinal].desktopRect);
        if (slotIndex < 0) {
            ++outcome.skipped;
            continue;
        }
        const RECT& target = slots[slotIndex].rect;
        WINDOWPLACEMENT placement = record.placement;
        const RECT targetScreen = {
            target.left + record.normalRelative.left,
            target.top + record.normalRelative.top,
            target.left + record.normalRelative.right,
            target.top + record.normalRelative.bottom,
        };
        // Screen -> workspace conversion for the write.
        placement.rcNormalPosition = {
            targetScreen.left - wsOrigin.x,
            targetScreen.top - wsOrigin.y,
            targetScreen.right - wsOrigin.x,
            targetScreen.bottom - wsOrigin.y,
        };
        // No-op skip: when positions round-trip unchanged (the common
        // unplug/replug case), the placement is already correct and the call
        // would only cost a synchronous round trip plus DWM invalidation.
        WINDOWPLACEMENT current{sizeof(WINDOWPLACEMENT)};
        if (GetWindowPlacement(record.hwnd, &current) &&
            current.showCmd == placement.showCmd &&
            current.rcNormalPosition.left == placement.rcNormalPosition.left &&
            current.rcNormalPosition.top == placement.rcNormalPosition.top &&
            current.rcNormalPosition.right == placement.rcNormalPosition.right &&
            current.rcNormalPosition.bottom == placement.rcNormalPosition.bottom) {
            ++outcome.restored;
            continue;
        }
        // Async so a hung target cannot stall the render thread; the flag is
        // OR'd in so WPF_RESTORETOMAXIMIZED survives. SetWindowPlacement
        // silently refuses higher-integrity windows either way - they stay
        // wherever Windows' reflow left them and count as skipped.
        placement.flags |= WPF_ASYNCWINDOWPLACEMENT;
        if (SetWindowPlacement(record.hwnd, &placement)) {
            ++outcome.restored;
        } else {
            ++outcome.skipped;
        }
    }
    return outcome;
}

} // namespace glassdesk
