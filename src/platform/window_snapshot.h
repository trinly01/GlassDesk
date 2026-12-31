#pragma once

// Window-placement snapshot/restore for the unplug cycle. When the glasses
// leave, the activation unwinds and the virtual outputs leave the desktop
// with it; Windows reflows their windows onto visible displays. The snapshot
// taken at that moment is replayed after the next activation reattaches the
// virtuals, so the spatial layout comes back as it was. Everything here is
// best-effort: vanished or higher-integrity windows are counted and skipped,
// never fatal.

#include <cstdint>
#include <string>
#include <vector>

#include <windows.h>

namespace glassdesk {

struct VirtualWindowPlacement {
    HWND hwnd = nullptr;
    uint32_t processId = 0;
    // Index into the x-sorted virtual output list at capture time. The same
    // ordinal maps to the same spatial slot after reattach, which makes the
    // record immune to \\.\DISPLAYn name churn across detach cycles.
    int monitorOrdinal = -1;
    WINDOWPLACEMENT placement{};
    // rcNormalPosition relative to the owning monitor's origin, so the
    // record survives the monitor's new absolute position after reattach.
    RECT normalRelative{};
};

struct VirtualOutputPlacement {
    std::wstring deviceName;
    RECT desktopRect{};
};

struct WorkspaceSnapshot {
    std::vector<VirtualWindowPlacement> windows;
    // x-sorted: ordinal identity for both windows and reattach slots.
    std::vector<VirtualOutputPlacement> outputs;
};

// Captures placements of all top-level windows currently living on the
// given virtual outputs, plus the outputs' own desktop positions. Called
// while the virtuals are still attached - i.e. during activation unwind,
// before the display guard detaches them.
WorkspaceSnapshot captureWorkspaceSnapshot(const std::vector<std::wstring>& virtualDeviceNames);

struct RestoreOutcome {
    int restored = 0;
    int skipped = 0;
};

// Replays a snapshot onto the currently attached virtual outputs. Windows
// are matched to monitors by x-order ordinal rather than device name.
RestoreOutcome restoreWorkspaceSnapshot(const WorkspaceSnapshot& snapshot,
                                        const std::vector<std::wstring>& currentVirtualNames);

// Relocates every visible top-level window sitting on the source display
// rect onto the target monitor, preserving size and window state. The
// glasses display has no usable desktop of its own - the compositor covers
// it completely - so anything that lands there is stranded and invisible.
// Windows owned by ownProcessId (the compositor and its prompts) and
// shell-owned windows (taskbar, desktop surfaces) are never moved. Windows
// that cannot be relocated - elevated ones refusing the placement write, or
// oversized ones whose center cannot clear the source even clamped - are
// counted through blockedCount so the failure is visible in the log rather
// than silently stranded. Returns the number of windows relocated.
int relocateStrayWindows(const RECT& sourceRect, const RECT& targetRect,
                         uint32_t ownProcessId, int* blockedCount = nullptr);

} // namespace glassdesk
