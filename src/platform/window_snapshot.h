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

} // namespace glassdesk
