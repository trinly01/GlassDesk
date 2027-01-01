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
    GetClassNameW(hwnd, record.className,
        static_cast<int>(std::size(record.className)));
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

struct SweepContext {
    RECT sourceRect{};
    RECT targetRect{};
    uint32_t ownPid = 0;
    POINT wsOrigin{};
    int relocated = 0;
    int blocked = 0;
};

// Caps one sweep's relocations: a pathological display full of strays is
// handled across successive sweeps instead of cascading windows off the
// target entirely.
constexpr int kMaxRelocationsPerSweep = 8;

// Shell-owned top-level windows must never be moved: the taskbar on the
// glasses display belongs to explorer, and fighting it fights the shell.
bool isShellWindow(HWND hwnd) {
    wchar_t className[64]{};
    if (GetClassNameW(hwnd, className, 64) == 0) {
        return false;
    }
    return wcscmp(className, L"Shell_TrayWnd") == 0 ||
        wcscmp(className, L"Shell_SecondaryTrayWnd") == 0 ||
        wcscmp(className, L"Progman") == 0 ||
        wcscmp(className, L"WorkerW") == 0 ||
        wcscmp(className, L"DV2ControlHost") == 0;
}

BOOL CALLBACK sweepWindowProc(HWND hwnd, LPARAM param) {
    auto* context = reinterpret_cast<SweepContext*>(param);
    if (context->relocated >= kMaxRelocationsPerSweep) {
        return FALSE;  // rest are next sweep's business; caps cascade overflow
    }
    if (!IsWindowVisible(hwnd)) {
        return TRUE;
    }
    RECT windowRect{};
    if (!GetWindowRect(hwnd, &windowRect)) {
        return TRUE;
    }
    // Center-point test: cheap, and a window straddling the boundary is
    // treated as belonging to whichever monitor holds its center.
    const POINT center{
        (windowRect.left + windowRect.right) / 2,
        (windowRect.top + windowRect.bottom) / 2};
    if (!PtInRect(&context->sourceRect, center)) {
        return TRUE;
    }
    DWORD processId = 0;
    GetWindowThreadProcessId(hwnd, &processId);
    if (processId == context->ownPid || isShellWindow(hwnd)) {
        return TRUE;
    }
    WINDOWPLACEMENT placement{sizeof(WINDOWPLACEMENT)};
    if (!GetWindowPlacement(hwnd, &placement)) {
        return TRUE;
    }
    // A maximized window ignores rcNormalPosition for its live rect: the
    // placement write alone only re-anchors where it restores, so it would
    // stay maximized on the source and be "moved" every sweep forever.
    // Normalize to SW_SHOWNORMAL and flag restore-to-maximized so Windows
    // re-maximizes it onto the monitor containing the new normal rect.
    const bool wasMaximized = placement.showCmd == SW_SHOWMAXIMIZED;
    if (wasMaximized) {
        placement.showCmd = SW_SHOWNORMAL;
        placement.flags |= WPF_RESTORETOMAXIMIZED;
    }
    // Keep the window's size and state; only its anchor moves. Strays
    // cascade within the target so several do not stack exactly. Windows
    // that fit are clamped inside the target; oversized ones are centered
    // on it instead - corner-clamping would push their far edge into the
    // void or back toward the source, a one-way rescue failure.
    const long width = placement.rcNormalPosition.right - placement.rcNormalPosition.left;
    const long height = placement.rcNormalPosition.bottom - placement.rcNormalPosition.top;
    const int cascade = context->relocated * 28;
    const long targetWidth = context->targetRect.right - context->targetRect.left;
    const long targetHeight = context->targetRect.bottom - context->targetRect.top;
    const long clampedLeft =
        (width <= targetWidth - 16)
            ? std::clamp<long>(
                  context->targetRect.left + 40 + cascade,
                  context->targetRect.left,
                  std::max<long>(
                      context->targetRect.left,
                      context->targetRect.right - width - 8))
            : context->targetRect.left + (targetWidth - width) / 2;
    const long clampedTop =
        (height <= targetHeight - 16)
            ? std::clamp<long>(
                  context->targetRect.top + 40 + cascade,
                  context->targetRect.top,
                  std::max<long>(
                      context->targetRect.top,
                      context->targetRect.bottom - height - 8))
            : context->targetRect.top + (targetHeight - height) / 2;
    // Refuse moves that cannot clear the source: a window so large that
    // even clamped placement leaves its center on the glasses rect would
    // churn every second for no benefit - it stays put instead.
    const POINT newCenter{
        static_cast<int>(clampedLeft + width / 2),
        static_cast<int>(clampedTop + height / 2)};
    if (PtInRect(&context->sourceRect, newCenter)) {
        ++context->blocked;
        return TRUE;
    }
    const RECT targetScreen = {
        static_cast<int>(clampedLeft), static_cast<int>(clampedTop),
        static_cast<int>(clampedLeft + width), static_cast<int>(clampedTop + height)};
    // Screen -> workspace conversion for the write, same as the restore.
    placement.rcNormalPosition = {
        targetScreen.left - context->wsOrigin.x,
        targetScreen.top - context->wsOrigin.y,
        targetScreen.right - context->wsOrigin.x,
        targetScreen.bottom - context->wsOrigin.y,
    };
    placement.flags |= WPF_ASYNCWINDOWPLACEMENT;
    if (SetWindowPlacement(hwnd, &placement)) {
        ++context->relocated;
        if (wasMaximized) {
            // WPF_RESTORETOMAXIMIZED is best-effort across window
            // managers; an explicit maximize is deterministic and a no-op
            // when the flag already did its job. Async so a hung target
            // cannot stall the render thread.
            ShowWindowAsync(hwnd, SW_MAXIMIZE);
        }
    } else {
        // Elevated windows silently refuse; counting them surfaces the
        // otherwise invisible failure in the log.
        ++context->blocked;
    }
    return TRUE;
}

} // namespace

int relocateStrayWindows(const RECT& sourceRect, const RECT& targetRect,
                         uint32_t ownProcessId, int* blockedCount) {
    SweepContext context;
    context.sourceRect = sourceRect;
    context.targetRect = targetRect;
    context.ownPid = ownProcessId;
    context.wsOrigin = workspaceOrigin();
    EnumWindows(sweepWindowProc, reinterpret_cast<LPARAM>(&context));
    if (blockedCount) {
        *blockedCount = context.blocked;
    }
    return context.relocated;
}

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
    outcome.slotsAvailable = static_cast<int>(slots.size());
    const POINT wsOrigin = workspaceOrigin();
    for (const VirtualWindowPlacement& record : snapshot.windows) {
        DWORD processId = 0;
        GetWindowThreadProcessId(record.hwnd, &processId);
        wchar_t className[std::size(record.className)] = {};
        const int classLength =
            GetClassNameW(record.hwnd, className, static_cast<int>(std::size(className)));
        // Windows class names are case-insensitive atoms, hence the folding
        // compare. A captured class that cannot be read back now means the
        // handle answers to something else - skip toward safety rather than
        // force-place a recycled window.
        const bool alive = IsWindow(record.hwnd) && processId == record.processId &&
            classLength > 0 && _wcsicmp(className, record.className) == 0;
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
