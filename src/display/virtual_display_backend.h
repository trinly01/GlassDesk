#pragma once

// Win32 implementation of the virtual-display backend for the indirect
// display driver (IddCx) family, currently the VirtualDrivers "Virtual
// Display" device. The backend only talks to Windows display configuration
// APIs; the driver itself is installed once, elevated, by
// scripts/install-vdd.ps1.
//
// Ownership model: GlassDesk records every output it attaches in a marker
// file, so cleanup after a crash is idempotent rather than dependent on a
// perfect shutdown. On startup, stale entries from a dead process are
// reclaimed or released.

#include <cstdint>
#include <string>
#include <vector>

namespace glassdesk {

struct VirtualOutputInfo {
    std::wstring deviceName;         // \.\DISPLAY10
    bool monitorConnected = false;   // driver spawned a monitor on this output
    bool attachedToDesktop = false;  // currently part of the Windows desktop
    int32_t desktopLeft = 0;
    int32_t desktopTop = 0;
};

class VirtualDisplayBackend {
public:
    // All outputs owned by the indirect display driver, whether or not a
    // monitor is connected and whether or not they are in the desktop.
    static std::vector<VirtualOutputInfo> enumerateOutputs();

    // True when the driver device is present and spawning monitors at all.
    static bool driverAvailable();

    // Attach an output to the desktop. The mode is applied exactly as passed;
    // the position must not overlap existing desktop area unless intended.
    // Returns false when Windows rejects the mode or the output has no
    // connected monitor.
    static bool attach(const std::wstring& deviceName, uint32_t width, uint32_t height,
        uint32_t refreshHz, int32_t x, int32_t y);

    // Remove an output from the desktop. Windows migrates stranded windows
    // back onto remaining displays by itself.
    static bool detach(const std::wstring& deviceName);

    // Batched variants: each staged change only writes the registry entry;
    // applyChanges() commits them all in a single desktop re-layout.
    // Attaching N monitors unbatched costs N full reconfigurations, each
    // stalling every display for hundreds of milliseconds.
    static bool stageAttach(const std::wstring& deviceName, uint32_t width, uint32_t height,
        uint32_t refreshHz, int32_t x, int32_t y);
    static bool stageDetach(const std::wstring& deviceName);
    static bool applyChanges();

    // Position helper: first free desktop column to the right of every
    // attached display, so attaching can never overlap existing content.
    static int32_t freeDesktopX();

    // Ownership marker: records outputs this process attached, with the
    // owning process id. Stale markers from dead processes are treated as
    // reclaimable by claimOrphanedOutputs().
    static void markOwned(const std::wstring& deviceName);
    static void unmarkOwned(const std::wstring& deviceName);
    static std::vector<std::wstring> ownedOutputs();
    // Outputs recorded by processes that no longer exist.
    static std::vector<std::wstring> orphanedOutputs();

private:
    static std::wstring markerPath();
};

} // namespace glassdesk
