// GlassDesk compositor application.
//
// Creates a borderless window on the XREAL glasses output, renders the spatial
// wall with a waitable flip-model swapchain on the output-owning adapter, and
// late-latches fused head orientation from a dedicated IMU thread.

#include "capture/desktop_duplication.h"
#include "display/virtual_display_backend.h"
#include "core/math3d.h"
#include "platform/dxgi_topology.h"
#include "platform/window_snapshot.h"
#include "render/d3d11_backend.h"
#include "render/scene_renderer.h"
#include "render/wall_layout.h"
#include "tracking/imu_tracker.h"
#include "tracking/view_orientation.h"
#include "ui/tray_icon.h"
#include "app/settings.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>

#include <windows.h>
#include <shellapi.h>
#include <process.h>
#include <io.h>
#include <fcntl.h>

namespace {

using namespace glassdesk;

std::atomic_bool g_quit = false;
std::atomic_bool g_topologyChanged = false;
std::atomic_bool g_recenterRequested = false;
// Tray interaction state. The tray runs on its own thread while the shell
// and render loops read these, so the shared values are atomics.
// The tray object and the live virtual count belong to the shell loop,
// not one compositor activation: they survive plug/unplug cycles.
std::atomic_uint32_t g_virtualCount = 0;
std::atomic_int g_pendingVirtualCount = -1;
// Window placements and virtual-output positions from the last activation
// unwind; replayed once after the next activation reattaches the virtuals.
// Only the render thread touches it, so no synchronization is needed.
WorkspaceSnapshot g_workspaceSnapshot;
std::wstring g_exePath;
std::atomic_bool g_displayChanged = false;

// The IMU stream is a device state change that must be reliably stopped even
// when the console window is closed or the user presses Ctrl+C.
BOOL WINAPI consoleControlHandler(DWORD controlType) {
    g_quit = true;
    if (controlType != CTRL_C_EVENT && controlType != CTRL_BREAK_EVENT) {
        // Windows ends the process as soon as this returns, so give the main
        // thread time to stop the stream and exit first.
        Sleep(5000);
    }
    return TRUE;
}

struct Options {
    std::wstring outputName;   // empty: auto-detect XREAL output
    std::wstring captureName;  // empty: auto-pick
    uint32_t virtualCount = 0;  // nonzero: attach this many virtual displays
    bool virtualCountSet = false;  // false: take the count from saved settings
    bool noCapture = false;
    bool noTracking = false;
    bool record = false;
    bool help = false;
    float verticalFovDeg = 23.5f;
    float predictMs = -1.0f;  // negative: half the frame period
    // The margin is also the decay floor of the adaptive controller
    // (FramePacer::minMargin_), so this value pins pose-to-photon latency
    // permanently, not just at startup. Render work after the latch is a
    // handful of draws plus a Present call - well under a millisecond - and
    // missed frames step the margin up on their own, so a low floor costs
    // nothing steady-state.
    float latchMarginMs = 3.0f;
};

void printUsage() {
    std::wcout <<
        L"GlassDesk compositor\n"
        L"\n"
        L"Usage: glassdesk [options]\n"
        L"\n"
        L"Options:\n"
        L"  --output \\\\.\\DISPLAY2   render to this output instead of auto-detecting\n"
        L"  --capture \\\\.\\DISPLAY1  capture this output into the central panel\n"
        L"  --no-capture            procedural test panel instead of desktop capture\n"
        L"  --virtual N             attach N virtual displays as a curved wall\n"
        L"  --no-tracking           render without the IMU (static wall)\n"
        L"  --record                start frame recording immediately (diagnostics)\n"
        L"  --fov-deg N             vertical field of view in degrees (default 23.5)\n"
        L"  --predict-ms N          extra prediction past pipeline latency in ms (default 0)\n"
        L"  --latch-margin-ms N     head-pose sampling time before vertical blank (default 5)\n"
        L"  --console               attach to the parent terminal for logs\n"
        L"  --help                  show this help\n"
        L"\n"
        L"Hotkeys (work from any app):\n"
        L"  Ctrl+Win+Home recenter\n"
        L"  Ctrl+Win+Esc  quit\n"
        L"  Ctrl+Win+F9   start/stop frame recording (diagnostics)\n"
        L"  Ctrl+Win+Del  reset wall size to default\n"
        L"  Ctrl+Win PgUp/PgDn or +/-  wall zoom in/out\n";
}

bool parseOptions(int argc, wchar_t* argv[], Options& options) {
    for (int index = 1; index < argc; ++index) {
        const std::wstring arg = argv[index];
        const wchar_t* value = index + 1 < argc ? argv[index + 1] : nullptr;
        if (arg == L"--help" || arg == L"-h" || arg == L"/?") {
            options.help = true;
            continue;
        } else if (arg == L"--console") {
            continue;  // consumed by the entry point before parsing
        } else if (arg == L"--no-capture") {
            options.noCapture = true;
            continue;
        } else if (arg == L"--no-tracking") {
            options.noTracking = true;
        } else if (arg == L"--record") {
            options.record = true;
            continue;
        } else if (value == nullptr) {
            return false;
        } else if (arg == L"--output") {
            options.outputName = value;
        } else if (arg == L"--capture") {
            options.captureName = value;
        } else if (arg == L"--virtual") {
            options.virtualCount = static_cast<uint32_t>(_wtoi(value));
            options.virtualCountSet = true;
        } else if (arg == L"--fov-deg") {
            options.verticalFovDeg = static_cast<float>(_wtof(value));
        } else if (arg == L"--predict-ms") {
            options.predictMs = static_cast<float>(_wtof(value));
        } else if (arg == L"--latch-margin-ms") {
            options.latchMarginMs = static_cast<float>(_wtof(value));
        } else {
            std::wcerr << L"Unknown option: " << arg << L"\n";
            return false;
        }
        ++index;
    }
    return true;
}

// Compact fingerprint of the current display configuration: which outputs
// are attached, where they sit in the virtual desktop, at what resolution
// and rotation. Win32-only and sub-millisecond, so the watcher thread can
// recompute it continuously at no measurable cost. Deliberately excludes
// refresh rate and DPI, which do not affect capture or arrangement.
inline std::string topologySignature() {
    std::string signature;
    DISPLAY_DEVICEW device{};
    device.cb = sizeof(device);
    for (DWORD index = 0; EnumDisplayDevicesW(nullptr, index, &device, 0); ++index) {
        if ((device.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) == 0) {
            continue;
        }
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        if (!EnumDisplaySettingsExW(device.DeviceName, ENUM_CURRENT_SETTINGS, &mode, 0)) {
            continue;
        }
        char entry[192];
        std::snprintf(entry, sizeof(entry), "%d:%d,%d-%ux%ux%u|",
            static_cast<int>(index),
            static_cast<int>(mode.dmPosition.x), static_cast<int>(mode.dmPosition.y),
            static_cast<unsigned>(mode.dmPelsWidth), static_cast<unsigned>(mode.dmPelsHeight),
            static_cast<unsigned>(mode.dmDisplayOrientation));
        signature += entry;
    }
    return signature;
}

// Sleep() rounds up to the ~15.6 ms system timer tick, which would stretch
// the idle poll to ~64 Hz and add up to ~12 ms of wake-up latency after
// idle. A high-resolution waitable timer waits at sub-millisecond
// precision and, unlike timeBeginPeriod, is unaffected by the Windows 11
// occlusion-based timer throttling.
void preciseSleepMs(double ms) {
    static HANDLE timer = [] {
        HANDLE handle = CreateWaitableTimerExW(
            nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (handle == nullptr) {
            handle = CreateWaitableTimerW(nullptr, FALSE, nullptr);
        }
        return handle;
    }();
    if (timer == nullptr) {
        Sleep(static_cast<DWORD>(ms));
        return;
    }
    LARGE_INTEGER due{};
    due.QuadPart = -static_cast<LONGLONG>(ms * 10000.0);
    if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
        WaitForSingleObject(timer, static_cast<DWORD>(ms + 64));
    } else {
        Sleep(static_cast<DWORD>(ms));
    }
}

template <typename Predicate>
std::optional<DxgiOutputInfo> findOutput(const DxgiTopology& topology, Predicate matches) {
    for (const DxgiAdapterInfo& adapter : topology.adapters) {
        for (const DxgiOutputInfo& output : adapter.outputs) {
            if (output.attachedToDesktop && matches(adapter, output)) {
                return output;
            }
        }
    }
    return std::nullopt;
}

void launchDriverInstaller();

LRESULT CALLBACK windowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_CLOSE:
        g_quit = true;
        return 0;
    case WM_DISPLAYCHANGE:
        g_displayChanged = true;
        return 0;
    case WM_POWERBROADCAST:
        // Resume from suspend leaves the duplication and IMU device in an
        // undefined state; the recovery machinery handles them but only
        // after discovering errors. Nudging revalidation makes recovery
        // deterministic and immediate. RESUMEAUTOMATIC is the first
        // broadcast sent on virtually every resume - modern standby and
        // many S3 resumes never emit RESUMESUSPEND.
        if (wParam == PBT_APMRESUMESUSPEND || wParam == PBT_APMRESUMEAUTOMATIC) {
            g_displayChanged = true;
        }
        return 0;
    default:
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
}

HWND createBorderlessWindow(int32_t left, int32_t top, int width, int height) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = windowProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"GlassDeskWindow";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassW(&wc);
    // TOOLWINDOW keeps the surface out of the taskbar and Alt+Tab: the
    // window is a passive output surface that accepts no input, so offering
    // it as a switchable task violates the meaning of both. The tray icon
    // is the app's only shell presence by design.
    const HWND hwnd = CreateWindowExW(
        WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        wc.lpszClassName, L"GlassDesk", WS_POPUP,
        left, top, width, height, nullptr, nullptr, wc.hInstance, nullptr);
    if (hwnd == nullptr) {
        throw std::runtime_error("failed to create the window");
    }
    // Explicit placement: never trust the create-time position on multimonitor
    // systems with mixed DPI scaling.
    SetWindowPos(
        hwnd, HWND_TOPMOST, left, top, width, height, SWP_SHOWWINDOW | SWP_NOACTIVATE);
    return hwnd;
}

struct ForeignTopmostProbe {
    HWND self = nullptr;
    DWORD pid = 0;
    RECT rect{};
    bool covered = false;
};

BOOL CALLBACK foreignTopmostProc(HWND candidate, LPARAM param) {
    auto* probe = reinterpret_cast<ForeignTopmostProbe*>(param);
    if (candidate == probe->self || !IsWindowVisible(candidate)) {
        return TRUE;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(candidate, &pid);
    if (pid == probe->pid ||
        (GetWindowLongW(candidate, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) {
        return TRUE;
    }
    RECT r{};
    if (GetWindowRect(candidate, &r) &&
        r.left < probe->rect.right && r.right > probe->rect.left &&
        r.top < probe->rect.bottom && r.bottom > probe->rect.top) {
        probe->covered = true;
        return FALSE;
    }
    return TRUE;
}

// Picks the largest work area that does not intersect the glasses
// Ties break leftmost. Every output except the glasses one is a wall
// panel, so virtuals, the primary, and secondary physical monitors are
// all equally valid refuges.
struct SweepTargetPick {
    RECT best{};
    bool have = false;
    const RECT* exclude = nullptr;
};

BOOL CALLBACK sweepTargetProc(HMONITOR monitor, HDC, LPRECT, LPARAM param) {
    auto* pick = reinterpret_cast<SweepTargetPick*>(param);
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(monitor, &info)) {
        return TRUE;
    }
    RECT overlap{};
    // Exclusion tests the full monitor rect: a taskbar strip overlapping
    // the glasses edge must not make a monitor eligible, but placement
    // uses the work area so rescued windows stay clear of taskbars.
    // Largest area wins - wide strays centered on narrow portrait refuges
    // spill back over the glasses edge; ties break leftmost.
    if (IntersectRect(&overlap, &info.rcMonitor, pick->exclude)) {
        return TRUE;
    }
    const long area = static_cast<long>(info.rcWork.right - info.rcWork.left) *
        (info.rcWork.bottom - info.rcWork.top);
    const long bestArea = static_cast<long>(pick->best.right - pick->best.left) *
        (pick->best.bottom - pick->best.top);
    if (!pick->have || area > bestArea ||
        (area == bestArea && info.rcWork.left < pick->best.left)) {
        pick->best = info.rcWork;
        pick->have = true;
    }
    return TRUE;
}

// Foreign always-on-top windows outrank this one in the topmost band by
// recency: Snipping Tool's frozen capture overlay is the common case, and
// while it covers the glasses output DWM stops composing our frames, so the
// wearer sees its still image and head tracking appears dead even though
// the wall keeps rendering behind it.
bool foreignTopmostCoversWindow(HWND hwnd) {
    ForeignTopmostProbe probe{};
    probe.self = hwnd;
    probe.pid = GetCurrentProcessId();
    if (!GetWindowRect(hwnd, &probe.rect)) {
        return false;
    }
    EnumWindows(foreignTopmostProc, reinterpret_cast<LPARAM>(&probe));
    return probe.covered;
}

// Returns the refresh rate while the output is still where the window was
// placed, or 0 once it has moved, been resized, or been unplugged.
// Switch the output to the highest refresh rate it exposes at the given
// resolution. The frame period halves at 120 Hz, and prediction error scales
// with the square of the prediction horizon, so this is the largest single
// smoothness win the hardware offers. The change is dynamic: nothing is
// written to the registry and the mode reverts on reboot.
uint32_t switchToHighestRefreshRate(const std::wstring& deviceName, uint32_t width, uint32_t height) {
    DEVMODEW current{};
    current.dmSize = sizeof(current);
    if (!EnumDisplaySettingsW(deviceName.c_str(), ENUM_CURRENT_SETTINGS, &current)) {
        return 0;
    }
    uint32_t best = current.dmDisplayFrequency;
    DEVMODEW mode{};
    for (int index = 0;; ++index) {
        mode = {};
        mode.dmSize = sizeof(mode);
        if (!EnumDisplaySettingsW(deviceName.c_str(), index, &mode)) {
            break;
        }
        if (mode.dmPelsWidth == width && mode.dmPelsHeight == height &&
            mode.dmBitsPerPel == current.dmBitsPerPel && mode.dmDisplayFrequency > best) {
            best = mode.dmDisplayFrequency;
        }
    }
    if (best == current.dmDisplayFrequency) {
        return best;
    }
    mode = {};
    mode.dmSize = sizeof(mode);
    EnumDisplaySettingsW(deviceName.c_str(), ENUM_CURRENT_SETTINGS, &mode);
    mode.dmDisplayFrequency = best;
    mode.dmFields = DM_DISPLAYFREQUENCY;
    if (ChangeDisplaySettingsExW(deviceName.c_str(), &mode, nullptr, 0, nullptr) !=
        DISP_CHANGE_SUCCESSFUL) {
        return current.dmDisplayFrequency;
    }
    return best;
}

uint32_t refreshRateIfUnchanged(const DxgiOutputInfo& output, uint32_t width, uint32_t height) {
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    const bool unchanged =
        EnumDisplaySettingsW(output.deviceName.c_str(), ENUM_CURRENT_SETTINGS, &mode) &&
        mode.dmPosition.x == output.desktopLeft && mode.dmPosition.y == output.desktopTop &&
        mode.dmPelsWidth == width && mode.dmPelsHeight == height;
    return unchanged ? mode.dmDisplayFrequency : 0;
}

enum Hotkey { kRecenter = 1, kQuit, kRecord, kZoomIn, kZoomOut, kWallReset };

// Default eye-to-wall distance; Ctrl+Win+Del (or Z) restores it. Range is
// enforced at load below.
constexpr float kDefaultWallDistanceMeters = 2.2f;

// Key choices avoid documented shell reservations in the Win+Ctrl space:
// Ctrl+Win+Q is Quick Assist, Ctrl+Win+digit switches taskbar-pinned apps,
// Ctrl+Win+arrows are snap/virtual-desktop behavior, Ctrl+Win+Space
// switches input language, and Ctrl+Win+C/M/N/O/Enter are accessibility.
// Delete, End and Home carry no shell meaning.
void registerHotkeys() {
    const struct { Hotkey id; UINT key; } hotkeys[] = {
        {kRecenter, VK_HOME}, {kRecenter, 'R'}, {kQuit, VK_ESCAPE}, {kRecord, VK_F9},
        // Both the row key and the numpad key for each direction: which one
        // a handheld or keyboard actually has varies.
        {kZoomIn, VK_OEM_PLUS}, {kZoomIn, VK_ADD}, {kZoomIn, VK_PRIOR},
        {kZoomOut, VK_OEM_MINUS}, {kZoomOut, VK_SUBTRACT}, {kZoomOut, VK_NEXT},
        // Ctrl+Win+Backspace and Ctrl+Win+row digits are shell-owned on
        // current Windows builds (verified by probing registration with the
        // app stopped); the shell claims only the row digits, so numpad 0
        // survives for keyboards that have one. Reset is harmless and
        // reversible, so it can afford redundant bindings: Del is the
        // primary, Z the far-from-the-zoom-keys alternative.
        {kWallReset, VK_DELETE}, {kWallReset, 'Z'}, {kWallReset, VK_NUMPAD0}};
    for (const auto& hotkey : hotkeys) {
        if (!RegisterHotKey(
                nullptr, hotkey.id, MOD_CONTROL | MOD_WIN | MOD_NOREPEAT, hotkey.key)) {
            std::cerr << "hotkey " << hotkey.id << " is already used by another app\n";
        }
    }
}

// Writes every eighth frame and its orientation to frames/ for diagnostics.
class FrameRecorder {
public:
    void toggle() {
        recording_ = !recording_;
        index_ = 0;
        if (recording_) {
            CreateDirectoryW(L"frames", nullptr);
            log_.open("frames/orientations.csv");
        } else {
            log_.close();
        }
        std::cout << "frame recording " << (recording_ ? "on" : "off") << "\n";
    }

    bool recording() const { return recording_; }

    // Call before presenting: the backbuffer is not readable afterwards.
    // The bitmap snapshot is only a GPU-side copy here; the blocking map
    // and encode happen in flush() after the present, where the frame's
    // slack absorbs them instead of the latch-to-present window.
    void record(D3D11PresentTarget& target, double seconds, const Quat& camera, const Quat& fused) {
        if (!recording_ || index_ >= kMaxFrames * kStride) {
            return;
        }
        const int iteration = index_++;
        if (iteration % kStride == 0 && target.snapshotBackbuffer()) {
            pendingFrame_ = iteration / kStride;
        }
        log_ << iteration << ',' << seconds;
        for (const Quat& q : {camera, fused}) {
            log_ << ',' << q.w << ',' << q.x << ',' << q.y << ',' << q.z;
        }
        log_ << '\n';
    }

    // Call after presenting: writes any pending snapshot to disk.
    void flush(D3D11PresentTarget& target) {
        if (pendingFrame_ >= 0) {
            char path[64];
            std::snprintf(path, sizeof(path), "frames/frame%04d.bmp", pendingFrame_);
            target.writeSnapshotToFile(path);
            pendingFrame_ = -1;
        }
    }

private:
    static constexpr int kStride = 8;
    static constexpr int kMaxFrames = 240;

    std::ofstream log_;
    bool recording_ = false;
    int index_ = 0;
    int pendingFrame_ = -1;
};

// One captured desktop output feeding one wall panel.
struct CaptureSource {
    DesktopDuplication duplication;
    std::wstring deviceName;
    // Output geometry in the Windows virtual desktop, for topology-faithful
    // wall placement. Filled after capture initialization.
    float desktopCenterX = 0.0f;
    float desktopCenterY = 0.0f;
    int32_t desktopLeft = 0;
    int32_t desktopTop = 0;
    uint32_t pixelWidth = 1920;
    uint32_t pixelHeight = 1080;
    bool isPrimary = false;
};

// The glasses vanished: the compositor unwinds back to the shell loop,
// which parks until they return. Distinct from fatal errors so ordinary
// unplug/plug cycling is cheap and silent.
struct GlassesDisconnected {};

// Lightweight XREAL-presence check for the park/activate decision. Win32-only
// and sub-millisecond: the heavy DXGI topology probe would be wasted once or
// twice per second while parked. Mirrors the EDTA/vendor heuristics of the
// topology probe, and honors an explicit --output by matching that device.
inline bool glassesPresent(const std::wstring& outputName) {
    DISPLAY_DEVICEW device{};
    device.cb = sizeof(device);
    for (DWORD index = 0; EnumDisplayDevicesW(nullptr, index, &device, 0); ++index) {
        if ((device.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) == 0) {
            continue;
        }
        if (!outputName.empty()) {
            if (outputName == device.DeviceName) {
                return true;
            }
            continue;
        }
        DISPLAY_DEVICEW monitor{};
        monitor.cb = sizeof(monitor);
        if (!EnumDisplayDevicesW(device.DeviceName, 0, &monitor, 0)) {
            continue;
        }
        std::wstring combined = monitor.DeviceString;
        combined += L"|";
        combined += monitor.DeviceID;
        combined += L"|";
        combined += device.DeviceString;
        for (wchar_t& ch : combined) {
            ch = static_cast<wchar_t>(towlower(ch));
        }
        if (combined.find(L"xreal") != std::wstring::npos ||
            combined.find(L"air 2 pro") != std::wstring::npos ||
            combined.find(L"air2 pro") != std::wstring::npos ||
            combined.find(L"mrg3132") != std::wstring::npos ||
            combined.find(L"mrg3135") != std::wstring::npos) {
            return true;
        }
    }
    return false;
}

// Never-shown window owning the tray icon. Independent of the compositor
// window, which is created and destroyed per activation, so the indicator
// persists across plug/unplug cycles.
// Virtual-display driver payload, embedded as RCDATA resources so the
// distributed exe is a single file. IDs mirror the generated
// glassdesk_payload.rc in CMakeLists.txt. The relative paths reproduce the
// repo layout under the extraction root so install-vdd.ps1's -RepoRoot
// resolution works unchanged.
struct DriverPayloadEntry {
    UINT id;
    const wchar_t* relativePath;
};
constexpr DriverPayloadEntry kDriverPayload[] = {
    {2001, L"scripts\\install-vdd.ps1"},
    {2002, L"third_party\\vdd\\vdd_settings.xml"},
    {2003, L"third_party\\vdd\\driver\\MttVDD.inf"},
    {2004, L"third_party\\vdd\\driver\\MttVDD.cat"},
    {2005, L"third_party\\vdd\\driver\\MttVDD.dll"},
    {2006, L"third_party\\vdd\\driver\\vdd_settings.xml"},
    {2007, L"build\\glassdesk-vddsetup.exe"},
};

void createDirectoriesFor(const std::wstring& path) {
    // Every separator prefix is a parent directory; the final component is
    // the file itself and must not be created.
    for (size_t i = 3; i < path.size(); ++i) {
        if (path[i] == L'\\' || path[i] == L'/') {
            CreateDirectoryW(path.substr(0, i).c_str(), nullptr);
        }
    }
}

bool writeResourceToFile(UINT id, const std::wstring& destination) {
    HRSRC res = FindResourceW(nullptr, MAKEINTRESOURCEW(id), RT_RCDATA);
    if (res == nullptr) {
        return false;
    }
    const DWORD size = SizeofResource(nullptr, res);
    HGLOBAL loaded = LoadResource(nullptr, res);
    const void* data = loaded == nullptr ? nullptr : LockResource(loaded);
    if (data == nullptr || size == 0) {
        return false;
    }
    createDirectoriesFor(destination);
    HANDLE file = CreateFileW(destination.c_str(), GENERIC_WRITE, 0, nullptr,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD written = 0;
    const BOOL ok = WriteFile(file, data, size, &written, nullptr) && written == size;
    CloseHandle(file);
    return ok != FALSE;
}

bool extractDriverPayload(const std::wstring& root) {
    for (const DriverPayloadEntry& entry : kDriverPayload) {
        if (!writeResourceToFile(entry.id, root + L"\\" + entry.relativePath)) {
            std::cerr << "driver payload extraction failed for resource " << entry.id << "\n";
            return false;
        }
    }
    return true;
}

// Runs the bundled driver installer elevated. The script performs the full
// remove-stale-and-reinstall flow, so this doubles as clean install and
// repair. The payload is re-extracted on every request so the installer
// always matches the running exe, never a stale copy from an old install.
// After the driver reshapes the topology the watcher rebuilds the wall, and
// the forced reconcile converges the virtual count.
void launchDriverInstaller() {
    const std::wstring pkgRoot = settingsDirectory() + L"\\driver-pkg";
    if (!extractDriverPayload(pkgRoot)) {
        std::cerr << "driver payload could not be extracted\n";
        return;
    }
    const std::wstring script = pkgRoot + L"\\scripts\\install-vdd.ps1";
    const std::wstring arguments =
        L"-ExecutionPolicy Bypass -File \"" + script + L"\" -RepoRoot \"" + pkgRoot + L"\"";
    const HINSTANCE result = ShellExecuteW(nullptr, L"runas", L"powershell.exe",
        arguments.c_str(), nullptr, SW_SHOWNORMAL);
    if (reinterpret_cast<INT_PTR>(result) <= 32) {
        std::cerr << "driver installer launch failed\n";
    }
}

// ---- Tray thread ----
// TrackPopupMenu is modal: it hijacks its calling thread's message loop for
// as long as the menu is open. Showing it from the render thread froze
// capture, rendering and presentation, so the glasses went still exactly
// when the user opened the menu to look at it. The tray therefore lives on
// a dedicated UI thread with a real GetMessage loop, where modal blocking
// is harmless. Commands travel back through the same atomics as before.
inline constexpr UINT kTrayStatusMessage = WM_APP + 2;

std::atomic<HWND> g_trayHwnd = nullptr;
// Written by the shell loop, applied by the tray thread; creation-time
// application closes the race where a status post lands before the window
// exists. 0 = waiting for glasses, 1 = connected.
std::atomic<int> g_trayWantedStatus = 0;
// Wall distance in centimeters: the render loop owns the value, the tray
// reads it for menu radio states and writes requests back through
// g_pendingWallDistanceCm (-1 = no request).
std::atomic<int> g_wallDistanceCm = 220;
std::atomic<int> g_pendingWallDistanceCm = -1;
// First-run driver guidance: the shell sets it when the driver is missing
// and the prompt was never shown; the tray thread displays it once.
std::atomic<bool> g_driverPromptWanted = false;
std::atomic<bool> g_scalingPromptWanted = false;

struct TrayThreadState {
    glassdesk::TrayIcon tray;
    HICON iconConnected = nullptr;
    HICON iconWaiting = nullptr;
};

void applyTrayStatus(TrayThreadState& state) {
    if (g_trayWantedStatus.load() == 1) {
        state.tray.setStatus(state.iconConnected, L"GlassDesk - glasses connected");
    } else {
        state.tray.setStatus(state.iconWaiting, L"GlassDesk - waiting for glasses");
    }
}

LRESULT CALLBACK trayWindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    auto* state =
        reinterpret_cast<TrayThreadState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (message) {
    case kTrayMessage:
        if ((LOWORD(lParam) == WM_RBUTTONUP || LOWORD(lParam) == WM_CONTEXTMENU) && state) {
            // Modal blocking is fine here: this thread exists to be blocked.
            state->tray.showMenu(
                static_cast<uint32_t>(g_virtualCount), startWithWindowsEnabled(),
                static_cast<float>(g_wallDistanceCm.load()) / 100.0f,
                loadSettings().keepVirtualsWhenUnplugged);
        }
        return 0;
    case kTrayStatusMessage:
        if (state) {
            applyTrayStatus(*state);
        }
        return 0;
    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case kCmdRecenter:
            g_recenterRequested = true;
            return 0;
        case kCmdQuit:
            g_quit = true;
            return 0;
        case kCmdStartWithWindows:
            setStartWithWindows(!startWithWindowsEnabled(), g_exePath);
            return 0;
        case kCmdInstallDriver:
            launchDriverInstaller();
            return 0;
        case kCmdKeepVirtuals: {
            AppSettings settings = loadSettings();
            settings.keepVirtualsWhenUnplugged = !settings.keepVirtualsWhenUnplugged;
            saveSettings(settings);
            return 0;
        }
        default:
            if (LOWORD(wParam) >= kCmdVirtualCountBase &&
                LOWORD(wParam) <= kCmdVirtualCountBase + 3) {
                g_pendingVirtualCount =
                    static_cast<int>(LOWORD(wParam)) - static_cast<int>(kCmdVirtualCountBase);
                return 0;
            }
            if (LOWORD(wParam) >= kCmdWallDistanceBase &&
                LOWORD(wParam) <= kCmdWallDistanceBase + 2) {
                static constexpr int kPresetCm[] = {160, 220, 280};
                g_pendingWallDistanceCm =
                    kPresetCm[LOWORD(wParam) - kCmdWallDistanceBase];
                return 0;
            }
            break;
        }
        return DefWindowProcW(hwnd, message, wParam, lParam);
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
}

void trayThreadMain() {
    WNDCLASSW wc{};
    wc.lpfnWndProc = trayWindowProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"GlassDeskTrayWindow";
    RegisterClassW(&wc);
    const HWND hwnd = CreateWindowExW(
        0, wc.lpszClassName, L"GlassDeskTray", WS_OVERLAPPED,
        0, 0, 0, 0, nullptr, nullptr, wc.hInstance, nullptr);
    if (hwnd == nullptr) {
        return;
    }
    TrayThreadState state{};
    HINSTANCE instance = GetModuleHandleW(nullptr);
    state.iconConnected = static_cast<HICON>(LoadImageW(
        instance, MAKEINTRESOURCEW(101), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE));
    state.iconWaiting = static_cast<HICON>(LoadImageW(
        instance, MAKEINTRESOURCEW(102), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE));
    state.tray.create(hwnd, state.iconWaiting, L"GlassDesk - waiting for glasses");
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&state));
    g_trayHwnd = hwnd;
    // Close the creation race: any status posted before the window existed
    // is superseded by simply applying the wanted status now.
    applyTrayStatus(state);
    if (g_driverPromptWanted.exchange(false)) {
        state.tray.showNotification(L"GlassDesk setup",
            L"Virtual monitors need the display driver: right-click this icon and "
            L"choose Install / repair virtual display driver.");
    }
    if (g_scalingPromptWanted.exchange(false)) {
        state.tray.showNotification(L"GlassDesk: sharper text",
            L"Wall zoom cannot beat the pixel budget. For comfortable text, set "
            L"scaling to 125-150% in Windows Settings > Display. Virtual monitors "
            L"can always run 150% - nothing physical depends on them.");
    }
    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0)) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    g_trayHwnd = nullptr;
}

// Posts a status change to the tray thread; safe before the window exists.
void postTrayStatus(bool connected) {
    g_trayWantedStatus = connected ? 1 : 0;
    if (const HWND hwnd = g_trayHwnd.load()) {
        PostMessageW(hwnd, kTrayStatusMessage, 0, 0);
    }
}

// Detaches every GlassDesk workspace virtual display when an activation
// ends, however it ends - glasses disconnect or process exit alike. An
// invisible output left behind strands windows and the cursor in space the
// user cannot see, so the default is to unwind the whole set; the tray
// toggle opts back into persistence for docked setups. Windows migrates
// stranded windows back to the remaining displays when an output leaves
// the desktop, so the user is never locked out.
class VirtualDisplayGuard {
public:
    ~VirtualDisplayGuard() {
        // Destructors run during exception unwinding, so nothing here may
        // throw: a terminate mid-cleanup is worse than a partial detach,
        // which the next launch repairs through adoption or orphan cleanup.
        try {
            // g_quit distinguishes process exit (always clean up - unmanaged
            // virtuals would be true orphans) from an activation unwind, where
            // the keep-toggle may legitimately leave the topology alone.
            const bool keepParked = !g_quit.load() && loadSettings().keepVirtualsWhenUnplugged;
            bool staged = false;
            for (const std::wstring& name : attached_) {
                if (!keepParked) {
                    staged |= VirtualDisplayBackend::stageDetach(name);
                }
            }
            // Unmarking is only safe once the detach actually committed:
            // a failed apply leaves the display attached, and dropping its
            // marker would hide it from every future orphan sweep.
            const bool committed = staged ? VirtualDisplayBackend::applyChanges() : true;
            for (const std::wstring& name : attached_) {
                if (!keepParked && committed) {
                    VirtualDisplayBackend::unmarkOwned(name);
                }
            }
        } catch (...) {
        }
    }
    void add(const std::wstring& name) { attached_.push_back(name); }
    // Keeps the unwind set equal to the live attached set: displays adopted
    // into the workspace detach with the activation just like self-attached
    // ones, or they would linger invisibly while the glasses are away.
    void sync(const std::vector<std::wstring>& names) {
        attached_.erase(std::remove_if(attached_.begin(), attached_.end(),
            [&](const std::wstring& name) {
                return std::ranges::find(names, name) == names.end();
            }), attached_.end());
        for (const std::wstring& name : names) {
            if (!owns(name)) {
                attached_.push_back(name);
            }
        }
    }
    bool owns(const std::wstring& name) const {
        return std::find(attached_.begin(), attached_.end(), name) != attached_.end();
    }
    // Drops tracking and the ownership marker without touching the
    // display: used when the detach was already staged and committed by a
    // batched applyChanges().
    void forget(const std::wstring& name) {
        const auto it = std::find(attached_.begin(), attached_.end(), name);
        if (it != attached_.end()) {
            attached_.erase(it);
        }
        VirtualDisplayBackend::unmarkOwned(name);
    }

private:
    std::vector<std::wstring> attached_;
};

// Desktop rects of every output currently in the topology, physical and
// virtual alike. Used to keep restored virtual positions from colliding
// with displays that moved while the glasses were away.
std::vector<RECT> attachedDesktopRects() {
    std::vector<RECT> rects;
    for (int index = 0; index < 64; ++index) {
        DISPLAY_DEVICEW device{};
        device.cb = sizeof(device);
        if (!EnumDisplayDevicesW(nullptr, index, &device, 0)) {
            break;
        }
        if ((device.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) == 0) {
            continue;
        }
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        if (EnumDisplaySettingsExW(device.DeviceName, ENUM_CURRENT_SETTINGS, &mode, 0)) {
            rects.push_back({mode.dmPosition.x, mode.dmPosition.y,
                mode.dmPosition.x + static_cast<int>(mode.dmPelsWidth),
                mode.dmPosition.y + static_cast<int>(mode.dmPelsHeight)});
        }
    }
    return rects;
}

void run(const Options& options) {
    // Wearing the glasses IS active use, but Windows sees no input: without
    // this the machine suspends mid-wear at the idle timeout. System-wide
    // only - display power-off is fine since the panel is elsewhere.
    SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED);
    struct ExecutionStateRestore {
        ~ExecutionStateRestore() { SetThreadExecutionState(ES_CONTINUOUS); }
    } executionStateRestore;

    const DxgiTopology topology = enumerateDxgiTopology();
    auto output = findOutput(topology, [&](const auto&, const DxgiOutputInfo& candidate) {
        return options.outputName.empty() ? candidate.suspectedXrealAir
                                          : candidate.deviceName == options.outputName;
    });
    if (!output) {
        throw GlassesDisconnected{};
    }
    const uint32_t width = static_cast<uint32_t>(output->desktopRight - output->desktopLeft);
    const uint32_t height = static_cast<uint32_t>(output->desktopBottom - output->desktopTop);

    // Default to another output on the same adapter: for the target handheld
    // that is the internal panel, and it avoids every cross-GPU copy.
    std::optional<DxgiOutputInfo> captureOutput;
    if (!options.noCapture) {
        captureOutput = findOutput(
            topology, [&](const DxgiAdapterInfo& adapter, const DxgiOutputInfo& candidate) {
                if (!options.captureName.empty()) {
                    return candidate.deviceName == options.captureName;
                }
                return candidate.deviceName != output->deviceName &&
                    std::ranges::any_of(adapter.outputs, [&](const DxgiOutputInfo& sibling) {
                        return sibling.deviceName == output->deviceName;
                    });
            });
        if (!captureOutput) {
            std::cerr << "no output to capture; showing the test pattern\n";
        }
    }

    const uint32_t refreshHz = switchToHighestRefreshRate(output->deviceName, width, height);

    const Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter = findAdapterForOutput(output->deviceName);
    if (!adapter) {
        throw std::runtime_error("no DXGI adapter owns the glasses output");
    }
    const HWND hwnd = createBorderlessWindow(
        output->desktopLeft, output->desktopTop, static_cast<int>(width), static_cast<int>(height));
    // The window must die with its activation: it is fullscreen, popup and
    // topmost, and its last presented frame stays visible as long as the
    // window exists. Leaking it across an unplug/replug cycle stacked frozen
    // zombie copies of the compositor output over whatever monitor happened
    // to occupy the stale coordinates - physical ones included.
    struct WindowDestroyer {
        HWND hwnd;
        ~WindowDestroyer() { DestroyWindow(hwnd); }
    } windowDestroyer{hwnd};
    registerHotkeys();

    D3D11PresentTarget target;
    target.initialize(adapter.Get(), hwnd, width, height);
    target.setTiming(refreshHz, options.latchMarginMs);
    // Measured on-device: the pipeline-latency term alone lands the predicted
    // pose closest to photon time; adding a scanout lead over-predicts and
    // makes text swim during head motion.
    const float predictMs =
        options.predictMs >= 0.0f ? options.predictMs : 0.0f;
    SceneRenderer renderer;
    renderer.initialize(target.device());
    std::wcout << L"Glasses: " << output->deviceName << L" " << width << L"x" << height << L" @ "
               << refreshHz << L" Hz\n";

    ImuTracker tracker;
    bool tracking = false;
    if (!options.noTracking) {
        std::string error;
        tracking = tracker.start(error);
        if (!tracking) {
            std::cerr << "head tracking unavailable, continuing static: " << error << "\n";
        }
    }

    // Virtual mode: GlassDesk manages a target number of virtual displays.
    // Orphans from a crashed previous run are released once at startup, so
    // restarting never accumulates invisible desktops.
    VirtualDisplayGuard virtualGuard;
    std::vector<std::wstring> virtualNames;
    // Declared after the guard so it unwinds first on disconnect: captures
    // window placements while the virtuals are still attached, before the
    // guard detaches them and Windows reflows their windows away.
    struct WorkspaceSnapshotOnExit {
        const std::vector<std::wstring>& names;
        ~WorkspaceSnapshotOnExit() {
            try {
                // Keep mode detaches nothing, so nothing reflows: capturing
                // frozen positions would only fuel a restore fighting the
                // user's own rearrangement. Skip the lifecycle entirely.
                if (!g_quit.load() && loadSettings().keepVirtualsWhenUnplugged) {
                    return;
                }
                WorkspaceSnapshot fresh = captureWorkspaceSnapshot(names);
                // The snapshot is a single-use restore token for the most
                // recent unplug. An empty capture means the previous restore
                // never fired - the windows never came back, as in rapid
                // re-unplug chains - so the unrestored token must survive
                // rather than be erased by reflow noise. Windows and outputs
                // stay atomic: every window record's monitorOrdinal indexes
                // the outputs array captured at the same moment, so
                // refreshing outputs alone would point ordinals at rects
                // from a topology the windows were never placed in. Stale
                // attach positions cost little - reconcile validates them
                // against occupied space either way.
                if (!fresh.windows.empty()) {
                    g_workspaceSnapshot = fresh;
                }
            } catch (...) {
            }
        }
    } snapshotOnExit{virtualNames};

    // Brings the attached virtual-display set to targetCount: adopts outputs
    // already in the desktop, attaches more when short, and releases owned
    // extras when the user lowers the count from the tray. Runs at startup
    // and whenever the tray menu changes the count; the topology watcher
    // picks up the resulting desktop changes and re-arranges the wall.
    const auto reconcileVirtualDisplays = [&](uint32_t targetCount) {
        if (targetCount == 0 && virtualNames.empty()) {
            return;
        }
        // Every change is staged first and committed by one applyChanges():
        // each unbatched apply forces a full desktop re-layout lasting
        // hundreds of milliseconds, so attaching three monitors used to
        // stall the compositor three times over. Staged devices still
        // report their old state to enumeration, so the pending lists
        // stand in for what the apply will produce.
        std::vector<std::wstring> pendingDetach;
        std::vector<std::wstring> pendingAttach;
        const auto isPending = [](const std::vector<std::wstring>& list,
                                  const std::wstring& name) {
            return std::ranges::find(list, name) != list.end();
        };

        // Release extras first, highest device numbers first.
        for (;;) {
            const auto outputs = VirtualDisplayBackend::enumerateOutputs();
            std::vector<VirtualOutputInfo> attached;
            for (const VirtualOutputInfo& info : outputs) {
                if (info.attachedToDesktop && !isPending(pendingDetach, info.deviceName)) {
                    attached.push_back(info);
                }
            }
            if (attached.size() <= targetCount) {
                break;
            }
            // Prefer releasing displays this process owns; but the tray
            // count is explicit user intent, so unattributed extras go too -
            // highest device numbers first, keeping the arrangement stable.
            auto victim = std::find_if(attached.rbegin(), attached.rend(),
                [&](const VirtualOutputInfo& info) { return virtualGuard.owns(info.deviceName); });
            if (victim == attached.rend()) {
                victim = std::find_if(attached.rbegin(), attached.rend(),
                    [](const VirtualOutputInfo&) { return true; });
            }
            const std::wstring name = victim->deviceName;
            if (!VirtualDisplayBackend::stageDetach(name)) {
                std::wcerr << L"failed to stage detach of " << name << L"\n";
                break;
            }
            std::wcout << L"releasing virtual display " << name << L"\n";
            pendingDetach.push_back(name);
        }

        // Attach or adopt until the target is met. New attaches prefer the
        // desktop positions recorded at the last unplug so the topology -
        // and therefore the wall - comes back as it was; slots now occupied
        // by moved physical displays fall through to fresh space.
        std::vector<RECT> occupiedRects = attachedDesktopRects();
        std::vector<RECT> assignedRects;
        size_t savedIndex = 0;
        int32_t freeRight = VirtualDisplayBackend::freeDesktopX();
        const auto rectsOverlap = [](const RECT& a, const RECT& b) {
            return a.left < b.right && a.right > b.left &&
                   a.top < b.bottom && a.bottom > b.top;
        };
        const auto nextSlot = [&]() -> std::pair<int32_t, int32_t> {
            while (savedIndex < g_workspaceSnapshot.outputs.size()) {
                const RECT saved = g_workspaceSnapshot.outputs[savedIndex++].desktopRect;
                const RECT candidate{saved.left, saved.top,
                    saved.left + 1920, saved.top + 1080};
                const bool clash =
                    std::ranges::any_of(occupiedRects,
                        [&](const RECT& r) { return rectsOverlap(candidate, r); }) ||
                    std::ranges::any_of(assignedRects,
                        [&](const RECT& r) { return rectsOverlap(candidate, r); });
                if (!clash) {
                    assignedRects.push_back(candidate);
                    return {saved.left, saved.top};
                }
            }
            int32_t fx = freeRight;
            for (;;) {
                const RECT candidate{fx, 0, fx + 1920, 1080};
                if (!std::ranges::any_of(assignedRects,
                        [&](const RECT& r) { return rectsOverlap(candidate, r); })) {
                    break;
                }
                fx += 1920;
            }
            freeRight = fx + 1920;
            assignedRects.push_back({fx, 0, fx + 1920, 1080});
            return {fx, 0};
        };
        for (;;) {
            const auto outputs = VirtualDisplayBackend::enumerateOutputs();
            size_t attachedCount = pendingAttach.size();
            for (const VirtualOutputInfo& info : outputs) {
                if (info.attachedToDesktop && !isPending(pendingDetach, info.deviceName)) {
                    ++attachedCount;
                }
            }
            if (attachedCount >= targetCount) {
                break;
            }
            const auto candidate = std::find_if(outputs.begin(), outputs.end(),
                [&](const VirtualOutputInfo& info) {
                    return info.monitorConnected && !info.attachedToDesktop &&
                        !isPending(pendingAttach, info.deviceName) &&
                        !isPending(pendingDetach, info.deviceName);
                });
            if (candidate == outputs.end()) {
                break;
            }
            // 120 Hz first, 60 Hz fallback: a driver that rejects the mode
            // fails the stage outright, and silently under-delivering the
            // count is worse than a slower panel.
            const auto [slotX, slotY] = nextSlot();
            const bool staged =
                VirtualDisplayBackend::stageAttach(candidate->deviceName, 1920, 1080, 120, slotX, slotY) ||
                VirtualDisplayBackend::stageAttach(candidate->deviceName, 1920, 1080, 60, slotX, slotY);
            if (!staged) {
                std::wcerr << L"failed to attach " << candidate->deviceName << L"\n";
                break;
            }
            std::wcout << L"attached virtual display " << candidate->deviceName << L"\n";
            pendingAttach.push_back(candidate->deviceName);
        }

        if (!pendingDetach.empty() || !pendingAttach.empty()) {
            if (VirtualDisplayBackend::applyChanges()) {
                for (const std::wstring& name : pendingDetach) {
                    virtualGuard.forget(name);
                }
                for (const std::wstring& name : pendingAttach) {
                    VirtualDisplayBackend::markOwned(name);
                    virtualGuard.add(name);
                }
                // A mid-scope detach (count reduction) reflows windows with
                // no snapshot capture behind it. Drop the window token so a
                // stale pre-reduction layout cannot survive to a later
                // unplug and teleport windows onto the wrong virtuals;
                // output positions stay - they are still topology truth.
                if (!pendingDetach.empty()) {
                    g_workspaceSnapshot.windows.clear();
                }
            } else {
                std::cerr << "virtual display reconfiguration failed to apply\n";
            }
        }

        // Refresh the name list from reality.
        virtualNames.clear();
        for (const VirtualOutputInfo& info : VirtualDisplayBackend::enumerateOutputs()) {
            if (info.attachedToDesktop) {
                virtualNames.push_back(info.deviceName);
            }
        }
        // Adopted outputs need the same ownership marker as self-attached
        // ones: unmarked, a crash would leave them invisible to the orphan
        // sweep at next launch and they would persist as phantom monitors.
        // markOwned dedupes, so calling it on every reconcile is safe.
        for (const std::wstring& name : virtualNames) {
            VirtualDisplayBackend::markOwned(name);
        }
        virtualGuard.sync(virtualNames);
    };

    // Orphaned markers are reclaimed regardless of the configured count:
    // zombies from a crashed run must not survive just because this run
    // wants zero virtuals. Detaches are staged and applied once - orphans
    // arrive in bursts after a crash, and each unbatched apply is a full
    // desktop re-layout.
    {
        const auto orphans = VirtualDisplayBackend::orphanedOutputs();
        // DISPLAYn numbers are recycled across boots and driver states, so
        // a stale marker can name an output that is no longer virtual at
        // all. Only detach names that still enumerate as MttVDD outputs -
        // detaching by name alone could unseat a physical display that
        // recycled the number.
        std::vector<std::wstring> virtualNames;
        for (const VirtualOutputInfo& info : VirtualDisplayBackend::enumerateOutputs()) {
            virtualNames.push_back(info.deviceName);
        }
        bool stagedAny = false;
        for (const std::wstring& orphan : orphans) {
            if (std::ranges::find(virtualNames, orphan) != virtualNames.end()) {
                std::wcerr << L"releasing orphaned virtual display " << orphan << L"\n";
                stagedAny |= VirtualDisplayBackend::stageDetach(orphan);
            }
        }
        // Markers are only dropped once the detach commits: an unapplied
        // orphan stays tracked and gets retried on the next launch. Markers
        // whose names no longer enumerate as virtual are dropped
        // unconditionally - a wrong-name marker can never be acted on safely.
        if (!stagedAny || VirtualDisplayBackend::applyChanges()) {
            for (const std::wstring& orphan : orphans) {
                VirtualDisplayBackend::unmarkOwned(orphan);
            }
        }
    }

    if (g_virtualCount > 0) {
        const auto initialOutputs = VirtualDisplayBackend::enumerateOutputs();
        const bool anyConnected = std::ranges::any_of(initialOutputs,
            [](const VirtualOutputInfo& info) { return info.monitorConnected; });
        if (!anyConnected) {
            std::cerr << "no virtual display monitors available; is the driver "
                         "installed? (scripts/install-vdd.ps1)\n";
        }
        reconcileVirtualDisplays(g_virtualCount);
    }

    // The workspace: capture sources keyed by output, the arranged panels,
    // and the source-to-panel mapping. relayoutWorkspace() rebuilds this
    // incrementally: outputs that survive a topology change keep their
    // duplication objects (and their textures, so their panels never flash),
    // only genuinely added or removed outputs create or destroy capture, and
    // pure rearrangement costs nothing but the arrangement math. Resolution
    // and rotation changes need no capture work at all - the mode change
    // invalidates the duplication and the access-lost recovery recreates it.
    // Wall zoom: the eye-to-wall distance is the comfort control. Smaller
    // means bigger panels; the angular layout keeps adjacency coherent at
    // any distance. Persisted, adjustable live from hotkeys or the tray.
    float wallDistanceMeters = loadSettings().wallDistanceMeters;
    if (wallDistanceMeters < 1.4f || wallDistanceMeters > 4.5f) {
        wallDistanceMeters = kDefaultWallDistanceMeters;
    }
    g_wallDistanceCm = static_cast<int>(wallDistanceMeters * 100.0f + 0.5f);

    std::vector<CaptureSource> sources;
    std::vector<SpatialPanel> panelStorage;
    std::vector<size_t> panelBySource;

    // Set whenever panel geometry or the capture set changes; the idle
    // skip must never outlive a relayout or the new wall would sit
    // unpresented until some unrelated activity woke the loop.
    bool layoutDirty = true;

    // Rebuilds the wall panels from the sources' stored desktop geometry.
    // Zoom calls this directly: it changes only the arrangement math, so
    // paying for a full topology enumeration - which scans every display
    // mode of every output, tens of milliseconds - per keypress would be
    // pure waste.
    const auto arrangePanels = [&]() {
        const size_t panelCount = sources.empty() ? 1 : sources.size();
        std::vector<TopologyPanelInput> topoInputs(panelCount);
        constexpr float kMetersPerPixel = 1.55f / 1920.0f;
        for (size_t i = 0; i < sources.size(); ++i) {
            TopologyPanelInput& input = topoInputs[i];
            input.widthMeters = static_cast<float>(sources[i].pixelWidth) * kMetersPerPixel;
            input.heightMeters = static_cast<float>(sources[i].pixelHeight) * kMetersPerPixel;
            input.desktopCenterX = sources[i].desktopCenterX;
            input.desktopCenterY = sources[i].desktopCenterY;
            input.pixelWidth = sources[i].pixelWidth;
            input.isPrimary = sources[i].isPrimary;
        }
        WallLayoutParams wallParams;
        wallParams.distanceMeters = wallDistanceMeters;
        panelStorage = arrangeTopologyWall(topoInputs, wallParams);
        // arrangeTopologyWall returns one panel per source in source order.
        panelBySource.assign(panelCount, 0);
        for (size_t i = 0; i < panelCount; ++i) {
            panelBySource[i] = i;
        }
        layoutDirty = true;
    };

    const auto relayoutWorkspace = [&]() {
        // The glasses mirror the real workspace: every attached output except
        // the glasses themselves is captured - physical monitors included.
        const DxgiTopology liveTopology = enumerateDxgiTopology();
        std::vector<std::wstring> wantedNames;
        if (!virtualNames.empty()) {
            for (const DxgiAdapterInfo& topoAdapter : liveTopology.adapters) {
                for (const DxgiOutputInfo& candidate : topoAdapter.outputs) {
                    if (candidate.attachedToDesktop &&
                        candidate.deviceName != output->deviceName) {
                        wantedNames.push_back(candidate.deviceName);
                    }
                }
            }
            std::ranges::sort(wantedNames);
        } else if (captureOutput) {
            wantedNames.push_back(captureOutput->deviceName);
        }

        // Incremental diff: move surviving sources over, create only new ones.
        std::vector<CaptureSource> rebuilt;
        for (const std::wstring& name : wantedNames) {
            auto existing = std::find_if(sources.begin(), sources.end(),
                [&](const CaptureSource& source) { return source.deviceName == name; });
            if (existing != sources.end()) {
                rebuilt.push_back(std::move(*existing));
                continue;
            }
            CaptureSource source;
            source.deviceName = name;
            try {
                source.duplication.initialize(target.device(), target.context(), name);
                std::wcout << L"capturing " << name << L"\n";
                rebuilt.push_back(std::move(source));
            } catch (const std::exception& error) {
                std::cerr << "capture unavailable for one output: " << error.what() << "\n";
            }
        }
        // Anything left in sources was removed from the desktop; its
        // duplication is destroyed with the vector.
        sources = std::move(rebuilt);

        // Refresh desktop geometry for topology-faithful placement.
        for (CaptureSource& source : sources) {
            for (const DxgiAdapterInfo& geoAdapter : liveTopology.adapters) {
                for (const DxgiOutputInfo& info : geoAdapter.outputs) {
                    if (info.deviceName != source.deviceName || !info.attachedToDesktop) {
                        continue;
                    }
                    source.desktopCenterX =
                        static_cast<float>(info.desktopLeft + info.desktopRight) * 0.5f;
                    source.desktopCenterY =
                        static_cast<float>(info.desktopTop + info.desktopBottom) * 0.5f;
                    source.desktopLeft = info.desktopLeft;
                    source.desktopTop = info.desktopTop;
                    source.pixelWidth =
                        static_cast<uint32_t>(info.desktopRight - info.desktopLeft);
                    source.pixelHeight =
                        static_cast<uint32_t>(info.desktopBottom - info.desktopTop);
                    source.isPrimary = info.desktopLeft == 0 && info.desktopTop == 0;
                }
            }
        }

        for (size_t i = 0; i < sources.size(); ++i) {
            std::printf("topology: %ls center=(%.0f,%.0f) %ux%u%s\n",
                sources[i].deviceName.c_str(), sources[i].desktopCenterX,
                sources[i].desktopCenterY, sources[i].pixelWidth, sources[i].pixelHeight,
                sources[i].isPrimary ? " PRIMARY" : "");
        }
        arrangePanels();
    };
    relayoutWorkspace();

    // Topology watcher: polls the cheap win32 signature, debounces until the
    // configuration is stable for 400 ms, then signals exactly once. Covers
    // every kind of change uniformly - hotplug, removal, rearrangement,
    // resolution, rotation, primary reassignment - because they all alter
    // the signature. The polling itself is sub-millisecond win32 registry
    // reads on a background thread: unmeasurable cost, no render-thread work.
    // Per-activation stop flag: the watcher must die with its activation
    // (unplugging tears the compositor down) without touching g_quit, which
    // belongs to the shell. Setting g_quit here killed the whole application
    // on the first ordinary disconnect.
    std::atomic_bool watcherStop = false;
    std::thread topologyWatcher([&watcherStop]() {
        std::string baseline = topologySignature();
        while (!g_quit && !watcherStop) {
            Sleep(500);
            std::string current = topologySignature();
            if (current == baseline) {
                continue;
            }
            // Display edits arrive as bursts; wait until the signature stops
            // changing before committing to a rebuild.
            for (;;) {
                Sleep(400);
                std::string settled = topologySignature();
                if (settled == current) {
                    break;
                }
                current = settled;
            }
            baseline = current;
            g_topologyChanged = true;
        }
    });
    // Joining on scope exit, exception paths included: a joinable thread
    // destroyed means std::terminate. g_quit is already set on every exit
    // path, so the watcher wakes within half a second and exits.
    struct WatcherJoiner {
        std::thread& thread;
        std::atomic_bool& stop;
        ~WatcherJoiner() {
            stop = true;
            if (thread.joinable()) {
                thread.join();
            }
        }
    } watcherJoiner{topologyWatcher, watcherStop};

    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    const double ticksPerSecond = static_cast<double>(frequency.QuadPart);
    LARGE_INTEGER start{};
    QueryPerformanceCounter(&start);
    double statsStart = 0.0;
    uint32_t statsFrames = 0;
    // Replay the unplug snapshot once the desktop has settled: the delay
    // lets Windows' own reconnect handling finish first so ours is the
    // last writer, and gives the just-attached virtuals time to enumerate.
    bool workspaceRestorePending = !g_workspaceSnapshot.windows.empty();
    // Mutable: an active left-button drag defers the restore rather than
    // teleporting the window out from under the cursor.
    double workspaceRestoreAtSeconds = 1.5;
    // Hard deadline for enumeration retries: virtuals that have not
    // surfaced by then never will, and the token is better consumed than
    // replayed into a much-later topology.
    const double workspaceRestoreDeadline = workspaceRestoreAtSeconds + 6.0;

    FrameRecorder recorder;
    if (options.record) {
        recorder.toggle();
    }
    Quat recenterInverse;
    Quat lastCamera;
    uint64_t lastCaptured = 0;
    bool haveRendered = false;
    bool recenter = true;
    uint32_t idleSkips = 0;
    double lastActiveSeconds = 0.0;
    float motionEma = 0.0f;
    Quat displayedCamera;
    bool poseFilterInit = false;
    double lastRenderSeconds = 0.0;
    double lastTopmostAssert = -1.0;
    double lastGlassesSweep = -1.0;
    int lastGuardRelocated = -1;
    int lastGuardBlocked = -1;
    bool guardDisabledLogged = false;
    float cutoffSmooth = 0.15f;
    std::cout << "Rendering. Ctrl+Win+Home = recenter, Ctrl+Win+Esc = quit." << std::endl;

    // The loop needs little CPU time but must wake promptly before each vertical
    // blank, even when other apps keep every core busy.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    // Converts the freshest fusion output into a render-frame view pose.
    // `horizonSeconds` is how far beyond the sample time to predict.
    const auto computeView = [](const OrientationSample& sample, float horizonSeconds) {
        // Second-order prediction: effective velocity = w + a*h/2 reproduces
        // w*h + a*h^2/2 exactly under constant angular acceleration.
        const Vec3 predGyro = sample.gyroSmoothRadPerSec +
            sample.gyroAccelRadPerSec2 * (0.5f * horizonSeconds);
        return renderFromFusion(sample.orientation.integrateGyro(
            predGyro, horizonSeconds));
    };

    // Squared quaternion chord distance, sign-independent; 1.5e-7 is about
    // 0.045 degrees of rotation, below visible jitter.
    const auto chordSq = [](const Quat& a, const Quat& b) {
        const float same =
            (a.w - b.w) * (a.w - b.w) + (a.x - b.x) * (a.x - b.x) +
            (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z);
        const float flipped =
            (a.w + b.w) * (a.w + b.w) + (a.x + b.x) * (a.x + b.x) +
            (a.y + b.y) * (a.y + b.y) + (a.z + b.z) * (a.z + b.z);
        return same < flipped ? same : flipped;
    };

    const auto totalCaptured = [&]() {
        uint64_t total = 0;
        for (const CaptureSource& source : sources) {
            total += source.duplication.framesCaptured();
        }
        return total;
    };
    const auto totalCopies = [&](bool partial) {
        uint64_t total = 0;
        for (const CaptureSource& source : sources) {
            total += partial ? source.duplication.partialCopies()
                             : source.duplication.fullCopies();
        }
        return total;
    };

    LONG lastCursorX = 0;
    LONG lastCursorY = 0;
    bool lastCursorShowing = false;
    uint64_t lastCursorGen = 0;
    bool zoomInRequested = false;
    bool zoomOutRequested = false;
    bool wallResetRequested = false;

    // Pickup auto-recenter. The first frame of an activation adopts the gaze
    // blindly, which is wrong whenever the glasses were plugged in resting
    // on a desk: the wall anchors to the desk pose and the user must know
    // the recenter hotkey to fix it. Deep stillness is the reliable "set
    // down" signal - a worn head cannot hold under 0.008 rad/s for twenty
    // seconds, while a resting glasses reads ~0.001-0.007 - and the pickup
    // sequence that follows ends with the user settled and looking forward:
    // exactly the right moment to adopt the gaze. False triggers are nearly
    // free because recentering an already-centered wall corrects almost
    // nothing, while a missed pickup leaves the wall anchored to furniture.
    int pickupState = 0;  // 0 idle, 1 deeply still, 2 settling after pickup motion
    double pickupStateSince = 0.0;

    // IMU tracker supervision. The tracker thread dies permanently on HID
    // device loss - a USB reset during resume from sleep is the realistic
    // trigger - and without restart the wall would stay gaze-locked off for
    // the rest of the activation. Retries run on this thread with capped
    // exponential backoff: a wedged device makes start() block on command
    // timeouts, so the cadence must degrade gracefully. A merely absent
    // device fails fast (enumeration throws before any command), which is
    // the common unplugged case.
    double trackingRetryAt = -1.0;
    int trackingAttempts = 0;
    if (!tracking && !options.noTracking) {
        // The initial start failed (IMU still enumerating after plug-in, or
        // a transient open failure): arm the same supervision so it
        // recovers without an app restart.
        trackingRetryAt = 2.0;
    }

    while (!g_quit) {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        const double seconds = static_cast<double>(now.QuadPart - start.QuadPart) / ticksPerSecond;

        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            if (message.message == WM_HOTKEY) {
                switch (message.wParam) {
                case kRecenter: recenter = true; break;
                case kQuit: g_quit = true; break;
                case kRecord: recorder.toggle(); break;
                case kZoomIn: zoomInRequested = true; break;
                case kZoomOut: zoomOutRequested = true; break;
                case kWallReset: wallResetRequested = true; break;
                }
            }
            DispatchMessageW(&message);
        }
        if (g_displayChanged.exchange(false)) {
            const uint32_t currentRefreshHz = refreshRateIfUnchanged(*output, width, height);
            if (currentRefreshHz == 0) {
                // The window would otherwise cover another monitor.
                throw GlassesDisconnected{};
            }
            target.setTiming(currentRefreshHz, options.latchMarginMs);
        }

        if (g_topologyChanged.exchange(false)) {
            // Windows pins windows to coordinates, not outputs: when the
            // desktop layout is rearranged the compositor window stays at
            // its stale coordinates, which may now belong to a physical
            // monitor. Rearrangement also does not fire WM_DISPLAYCHANGE, so
            // without this revalidation the window silently ends up covering
            // the wrong screen. Gone or resized glasses mean a full
            // reactivation; moved means the window simply follows.
            DEVMODEW glassesMode{};
            glassesMode.dmSize = sizeof(glassesMode);
            if (!EnumDisplaySettingsW(output->deviceName.c_str(), ENUM_CURRENT_SETTINGS, &glassesMode) ||
                static_cast<uint32_t>(glassesMode.dmPelsWidth) != width ||
                static_cast<uint32_t>(glassesMode.dmPelsHeight) != height) {
                throw GlassesDisconnected{};
            }
            if (glassesMode.dmPosition.x != output->desktopLeft ||
                glassesMode.dmPosition.y != output->desktopTop) {
                std::printf("glasses moved in the desktop layout; following\n");
                SetWindowPos(hwnd, HWND_TOPMOST,
                    glassesMode.dmPosition.x, glassesMode.dmPosition.y,
                    0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
                output->desktopLeft = glassesMode.dmPosition.x;
                output->desktopTop = glassesMode.dmPosition.y;
            }
            std::printf("display configuration changed; re-arranging the wall\n");
            relayoutWorkspace();
        }

        // Zoom changes only the arrangement math: capture objects,
        // textures, sources and panels all survive, so zooming is free of
        // flicker - and free of a topology enumeration per keypress.
        const auto applyWallDistance = [&](float meters) {
            wallDistanceMeters = std::clamp(meters, 1.4f, 4.5f);
            g_wallDistanceCm = static_cast<int>(wallDistanceMeters * 100.0f + 0.5f);
            AppSettings settings = loadSettings();
            settings.wallDistanceMeters = wallDistanceMeters;
            saveSettings(settings);
            arrangePanels();
        };
        // Multiplicative steps feel uniform; twelve percent per keypress.
        if (wallResetRequested) {
            wallResetRequested = false;
            applyWallDistance(kDefaultWallDistanceMeters);
        } else if (zoomInRequested || zoomOutRequested) {
            const float factor = zoomInRequested ? 1.0f / 1.12f : 1.12f;
            const float zoomTarget = wallDistanceMeters * factor;
            zoomInRequested = false;
            zoomOutRequested = false;
            applyWallDistance(zoomTarget);
        }
        // Tray commands arrive as cheap flag handoffs; the menu itself is
        // the tray thread's business and never blocks this loop.
        const int pendingWallDistance = g_pendingWallDistanceCm.exchange(-1);
        if (pendingWallDistance >= 0) {
            const float meters = static_cast<float>(pendingWallDistance) / 100.0f;
            applyWallDistance(meters);
        }
        const int pendingCount = g_pendingVirtualCount.exchange(-1);
        if (pendingCount >= 0) {
            const uint32_t targetCount = static_cast<uint32_t>(pendingCount);
            if (targetCount != g_virtualCount) {
                g_virtualCount = targetCount;
                AppSettings settings = loadSettings();
                settings.virtualCount = targetCount;
                saveSettings(settings);
                // Attaching or detaching reshapes the desktop; the topology
                // watcher notices and rebuilds capture once it settles.
                reconcileVirtualDisplays(targetCount);
            }
        }
        if (g_recenterRequested.exchange(false)) {
            recenter = true;
        }

        // Capture polling is cheap and non-blocking, and must keep running
        // even while idle or new desktop frames would never be noticed.
        // includeForeign=false for the post-latch pass: a foreign source's
        // render-thread upload is a CPU memcpy that can exceed the latch
        // margin, while its content is already ~11 ms stale by cap design -
        // the freshness win does not pay for the miss risk there.
        const auto pollCapture = [&](bool includeForeign) {
            for (size_t i = 0; i < sources.size(); ++i) {
                CaptureSource& source = sources[i];
                if (!includeForeign && source.duplication.crossDevice()) {
                    continue;
                }
                source.duplication.updateFrame();
                if (source.duplication.texture() != nullptr) {
                    SpatialPanel& panel = panelStorage[panelBySource[i]];
                    panel.texture = source.duplication.texture();
                    panel.quarterTurns = source.duplication.quarterTurns();
                    float aspect = static_cast<float>(source.duplication.height()) /
                        static_cast<float>(source.duplication.width());
                    if (panel.quarterTurns % 2 != 0) {
                        aspect = 1.0f / aspect;
                    }
                    panel.heightMeters = panel.widthMeters * aspect;
                }
            }
        };
        pollCapture(true);

        // Cursor sprite: the position is sampled fresh every render frame,
        // which is what makes mouse movement perfectly smooth at full render
        // rate instead of skipping between duplication deliveries. Positions
        // are in the upright desktop coordinate space, exactly matching the
        // panel geometry space, so no rotation math is involved anywhere.
        POINT cursorPoint{};
        GetCursorPos(&cursorPoint);
        CURSORINFO cursorInfo{};
        cursorInfo.cbSize = sizeof(cursorInfo);
        const bool cursorShowing =
            GetCursorInfo(&cursorInfo) && (cursorInfo.flags & CURSOR_SHOWING) != 0;
        uint64_t cursorGenTotal = 0;
        for (size_t i = 0; i < sources.size(); ++i) {
            CaptureSource& source = sources[i];
            SpatialPanel& panel = panelStorage[panelBySource[i]];
            panel.cursorTexture = nullptr;
            panel.cursorXorTexture = nullptr;
            cursorGenTotal += source.duplication.cursorGeneration();
            if (!cursorShowing || !source.duplication.cursorValid()) {
                continue;
            }
            const int32_t right = source.desktopLeft + static_cast<int32_t>(source.pixelWidth);
            const int32_t bottom = source.desktopTop + static_cast<int32_t>(source.pixelHeight);
            if (cursorPoint.x < source.desktopLeft || cursorPoint.x >= right ||
                cursorPoint.y < source.desktopTop || cursorPoint.y >= bottom) {
                continue;
            }
            const float widthF = static_cast<float>(source.pixelWidth);
            const float heightF = static_cast<float>(source.pixelHeight);
            panel.cursorU = static_cast<float>(
                cursorPoint.x - source.duplication.cursorHotX() - source.desktopLeft) / widthF;
            panel.cursorV = static_cast<float>(
                cursorPoint.y - source.duplication.cursorHotY() - source.desktopTop) / heightF;
            panel.cursorSizeU =
                static_cast<float>(source.duplication.cursorWidth()) / widthF;
            panel.cursorSizeV =
                static_cast<float>(source.duplication.cursorHeight()) / heightF;
            panel.cursorTexture = source.duplication.cursorTexture();
            panel.cursorXorTexture = source.duplication.cursorXorTexture();
        }
        // Cursor movement is a visual change and must release the idle skip
        // exactly like capture arrivals do, or the sprite would freeze in
        // place on a static desktop.
        const bool cursorChanged = cursorPoint.x != lastCursorX ||
            cursorPoint.y != lastCursorY || cursorShowing != lastCursorShowing ||
            cursorGenTotal != lastCursorGen;
        lastCursorX = cursorPoint.x;
        lastCursorY = cursorPoint.y;
        lastCursorShowing = cursorShowing;
        lastCursorGen = cursorGenTotal;
        if (tracking && !tracker.isRunning()) {
            tracking = false;
            trackingAttempts = 0;
            trackingRetryAt = seconds + 2.0;
            std::cerr << "head tracking lost; the screen now follows your head"
                      << " (retrying)" << std::endl;
        }
        if (!tracking && !options.noTracking && trackingRetryAt >= 0.0 &&
            seconds >= trackingRetryAt) {
            tracker.resetForRestart();
            std::string error;
            if (tracker.start(error)) {
                tracking = true;
                trackingAttempts = 0;
                trackingRetryAt = -1.0;
                std::cerr << "head tracking recovered" << std::endl;
            } else {
                ++trackingAttempts;
                trackingRetryAt = seconds + std::min(2.0 + 2.0 * trackingAttempts, 15.0);
                std::cerr << "head tracking retry failed: " << error << std::endl;
            }
        }

        OrientationSample sample;
        // A sample is only evidence of the current pose while it is fresh:
        // after tracker loss the ring keeps serving its last entry, and an
        // ungated stale sample would freeze the wall on an old orientation
        // while still counting as "have sample" for every downstream check.
        const bool haveSample = tracking && tracker.buffer().latest(sample) &&
            (now.QuadPart - sample.qpcTicks) / ticksPerSecond < 0.1;

        // No recomposition when nothing changed: the last presented frame
        // persists on screen by itself, and the frame-latency waitable is
        // never touched, so nothing can starve. A rough pose without
        // extrapolation is enough for the jitter-sized threshold. 6e-7 is
        // about 0.1 degrees: above the measured sensor noise floor at rest
        // (about 2e-7) and far below intentional head motion. Test-pattern
        // mode always renders because it animates with time.
        Quat roughCamera;
        if (haveSample) {
            roughCamera = recenterInverse * computeView(sample, 0.0f);
        }
        // Motion detection instead of a displacement deadzone: gating on pose
        // difference alone quantized slow head movement into visible steps,
        // because the panel only moved once enough displacement accumulated.
        // Angular velocity catches normal motion immediately, the pose delta
        // catches drift too slow for the velocity threshold, and the dwell
        // time keeps rendering continuous while any motion is ongoing.
        if (haveSample) {
            motionEma += (sample.gyroSmoothRadPerSec.length() - motionEma) * 0.15f;
        }
        // 0.02 rad/s is about 1.1 deg/s: above the measured noise floor of the
        // gyro magnitude at rest (about 0.01) and far below even careful head
        // motion, which is several degrees per second.
        if (haveSample) {
            switch (pickupState) {
            case 0:
                if (motionEma < 0.008f) {
                    pickupState = 1;
                    pickupStateSince = seconds;
                }
                break;
            case 1:
                if (motionEma >= 0.008f && seconds - pickupStateSince <= 20.0) {
                    // Rose too soon: micro-adjustment, not a pickup.
                    pickupState = 0;
                } else if (motionEma > 0.05f && seconds - pickupStateSince > 20.0) {
                    pickupState = 2;
                    pickupStateSince = seconds;
                }
                break;
            case 2:
                if (motionEma > 0.05f) {
                    // Still moving: keep waiting for the settle.
                    pickupStateSince = seconds;
                } else if (seconds - pickupStateSince > 1.2) {
                    std::printf("pickup detected; adopting the current view\n");
                    recenter = true;
                    pickupState = 0;
                }
                break;
            }
        }
        if (haveSample) {
            if (motionEma > 0.02f || chordSq(roughCamera, lastCamera) > 6e-7f) {
                lastActiveSeconds = seconds;
            }
        } else {
            // Without a fresh sample both motion signals are stale, not
            // evidence of current motion: an ungated frozen motionEma or
            // pose delta would pin lastActiveSeconds forever and hold the
            // loop at full render rate on a static desktop. Decay the EMA
            // so idle detection re-engages within about a second; real
            // motion rebuilds it within milliseconds once samples return.
            motionEma *= 0.98f;
        }
        if (workspaceRestorePending && seconds >= workspaceRestoreAtSeconds) {
            // A window mid-drag must not be teleported from under the
            // cursor; defer until the button is released.
            if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) {
                workspaceRestoreAtSeconds = seconds + 0.5;
            } else {
                const RestoreOutcome outcome =
                    restoreWorkspaceSnapshot(g_workspaceSnapshot, virtualNames);
                std::printf("workspace restore: %d windows restored, %d skipped\n",
                    outcome.restored, outcome.skipped);
                // Enumeration lag is not a verdict: when no slots resolved,
                // every skip was infrastructural, and consuming the token
                // would discard positions for windows that are still alive.
                // Retry until the deadline instead - the common slow-attach
                // case resolves within a second or two.
                if (outcome.slotsAvailable == 0 && !g_workspaceSnapshot.windows.empty() &&
                    seconds < workspaceRestoreDeadline) {
                    std::printf("  (no virtual slots enumerable yet; retrying)\n");
                    workspaceRestoreAtSeconds = seconds + 0.5;
                } else {
                    // Consume once: the token is spent whether every window
                    // restored or half skipped. Positions are current truth
                    // now, and a stale replay on a later activation would
                    // fight the user's own rearrangement.
                    g_workspaceSnapshot.windows.clear();
                    workspaceRestorePending = false;
                }
            }
        }
        // The glasses display has no usable desktop of its own - the
        // compositor covers it - yet Windows still places windows there:
        // they end up stranded and invisible under the wall. Sweep strays
        // onto the leftmost non-overlapping monitor so the wall keeps them
        // visible. A once-a-second poll with cheap center tests is the
        // right cost: event hooks would fire for every window move
        // system-wide. Skipped while the user is dragging anything.
        if (seconds - lastGlassesSweep >= 1.0) {
            lastGlassesSweep = seconds;
            if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) == 0) {
                const RECT glassesRect{output->desktopLeft, output->desktopTop,
                    output->desktopRight, output->desktopBottom};
                // Never sweep into the source itself: if every monitor
                // intersects the glasses rect the guard has no refuge and
                // sits this sweep out. The leftmost non-overlapping work
                // area wins - every output except the glasses one is a
                // wall panel, so virtuals, primary, and secondary panels
                // are all valid refuges.
                SweepTargetPick pick{};
                pick.exclude = &glassesRect;
                EnumDisplayMonitors(nullptr, nullptr, sweepTargetProc,
                                    reinterpret_cast<LPARAM>(&pick));
                if (pick.have) {
                    const RECT targetRect = pick.best;
                    int blocked = 0;
                    const int relocated = relocateStrayWindows(
                        glassesRect, targetRect, GetCurrentProcessId(), &blocked);
                    // Counts change only when strays arrive or clear;
                    // logging transitions keeps a permanently blocked
                    // window from printing every second forever.
                    if (relocated != lastGuardRelocated || blocked != lastGuardBlocked) {
                        lastGuardRelocated = relocated;
                        lastGuardBlocked = blocked;
                        if (relocated > 0 || blocked > 0) {
                            std::printf("glasses guard: moved %d stray windows, %d blocked "
                                        "(elevated or oversized)\n", relocated, blocked);
                        }
                    }
                    guardDisabledLogged = false;
                } else if (!guardDisabledLogged) {
                    guardDisabledLogged = true;
                    std::printf("glasses guard: idle - no monitor rect is safe to receive "
                                "stray windows\n");
                }
            }
        }
        // Among topmost windows the most recent assertion wins, so a foreign
        // overlay (Snipping Tool's frozen capture image is the common one)
        // can sit above the compositor and hide every frame we present.
        // Re-assert whenever one covers the glasses output; the probe is a
        // handful of window-manager calls at a quarter-second cadence.
        if (seconds - lastTopmostAssert >= 0.25) {
            lastTopmostAssert = seconds;
            if (foreignTopmostCoversWindow(hwnd)) {
                SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            }
        }
        const bool skipping = !sources.empty() && haveRendered && !recenter &&
            !layoutDirty && !recorder.recording() && totalCaptured() == lastCaptured &&
            !cursorChanged && seconds - lastActiveSeconds > 0.4;
        if (skipping) {
            ++idleSkips;
            // A head-locked wall is never truly static content: the pose
            // changes even when the desktop does not. VR compositors keep
            // pose correction running at display rate for exactly this
            // reason; here the pose is baked into each render, so starving
            // renders to capture trickles freezes head tracking at ~4 Hz.
            // Render at a reduced floor during idle instead - pose updates
            // land within ~33 ms, real motion still wakes to full rate
            // through the activity gates above, and skipping the remaining
            // frames keeps most of the power saving. When tracking is
            // absent the pose is frozen anyway, so the floor would only
            // re-render identical frames and stays off.
            if (!haveSample || seconds - lastRenderSeconds < 1.0 / 30.0) {
                preciseSleepMs(4.0);
                continue;
            }
        }

        // Reporting runs on every loop iteration so it also covers fully idle
        // periods, when no frame is ever rendered.
        if (seconds - statsStart >= 1.0) {
            const TrackerStats stats = tracker.stats();
            std::printf(
                "fps=%.1f latency=%.1fms missed=%u idle=%u motion=%.4f imu=%llu gaps=%llu captured=%llu cp=%llu/%llu\n",
                statsFrames / (seconds - statsStart),
                static_cast<double>(target.pacer().latency()) * 1000.0 / ticksPerSecond,
                target.pacer().missedFrames(),
                idleSkips,
                static_cast<double>(motionEma),
                static_cast<unsigned long long>(stats.sensorPackets),
                static_cast<unsigned long long>(stats.deviceTimestampGaps),
                static_cast<unsigned long long>(totalCaptured()),
                static_cast<unsigned long long>(totalCopies(true)),
                static_cast<unsigned long long>(totalCopies(false)));
            std::fflush(stdout);
            statsStart = seconds;
            statsFrames = 0;
            idleSkips = 0;
        }
        // A frame is about to be presented; any pending layout change has
        // now reached the screen.
        layoutDirty = false;

        // Wait for a free frame slot before starting the frame. This anchors
        // the loop to frame retirement, so the pose latch, render and present
        // all land in the quiet part of the vertical-blank cycle. The timeout
        // only guards against the waitable never re-signaling after a long
        // idle period without presents; presenting anyway is safe because
        // Present itself enforces the frame latency limit.
        target.waitForFrameSlot(500);
        const int64_t latchTime = target.waitForLatch();

        // Late acquire: the loop-top poll predates the frame-latency wait,
        // so anything the desktop produced during that wait would otherwise
        // present a full refresh late. A second non-blocking pass here costs
        // microseconds when nothing new arrived and picks up the youngest
        // possible desktop image when it did. AcquireNextFrame collapses
        // pending frames, so this never duplicates copies. Foreign sources
        // are skipped: their upload can outrun the latch margin and their
        // content is already throttle-stale by design.
        pollCapture(false);

        // With no fresh sample, hold the last measured pose rather than
        // snapping to the identity orientation: a frozen-but-correct wall
        // beats a wall that jumps to face forward during a tracking gap.
        Quat camera = lastCamera;
        if (haveSample) {
            const double horizon = predictMs / 1000.0 +
                static_cast<double>(latchTime + target.pacer().latency() - sample.qpcTicks) /
                    ticksPerSecond;
            const Quat view = computeView(
                sample, static_cast<float>(std::clamp(horizon, 0.0, 0.05)));
            bool snapped = false;
            if (recenter) {
                recenterInverse = recenterReference(view).conjugate();
                recenter = false;
                snapped = true;
            }
            camera = recenterInverse * view;
            // The idle comparison pose must be free of extrapolation, just
            // like the rough estimate it is compared against; extrapolation
            // noise would otherwise cause a few needless renders every second.
            lastCamera = recenterInverse * computeView(sample, 0.0f);

            // Adaptive low-pass on the rendered pose, the SO(3) form of the
            // 1€ filter: the cutoff frequency rises with measured head speed,
            // so the pose is heavily smoothed while still (the measured wander
            // is about 0.15 degrees peak-to-peak) and nearly unfiltered during
            // motion. The displayed pose always approaches the measured one
            // continuously, so unlike a hard freeze there are no teleports
            // when stillness detection flickers.
            //
            // A deadzone separates the regimes: the gyro magnitude noise floor
            // sits near 0.01 rad/s while deliberate motion starts above
            // ~0.04 rad/s, so speeds under ~1.4 deg/s keep the floor cutoff
            // and even slow pans open the filter fully. Without it the filter
            // lagged slow reading-speed pans just enough to feel like swim.
            //
            // The cutoff target is low-passed (~60 ms): motionEma flickers
            // around the deadzone at slow speeds, and an unfiltered cutoff
            // would bang between floor and open, making the pose stutter —
            // the same failure mode as the old binary freeze. Smoothing the
            // cutoff averages the flicker away while real motion still opens
            // the filter within a few frames.
            if (!poseFilterInit || snapped) {
                displayedCamera = camera;
                poseFilterInit = true;
            } else {
                const float dt = static_cast<float>(std::clamp(
                    seconds - lastRenderSeconds, 0.002, 0.05));
                const float excess =
                    motionEma > 0.025f ? motionEma - 0.025f : 0.0f;
                const float cutoffTarget = 0.15f + 3000.0f * excess;  // Hz
                cutoffSmooth += (cutoffTarget - cutoffSmooth) *
                    (1.0f - std::exp(-dt / 0.06f));
                const float omega = 6.2831853f * cutoffSmooth * dt;
                const float alpha = omega / (1.0f + omega);
                const Vec3 delta =
                    (displayedCamera.conjugate() * camera).toRotationVector();
                displayedCamera = (displayedCamera *
                                   Quat::fromRotationVector(delta * alpha))
                                      .normalized();
                camera = displayedCamera;
            }
        } else {
            poseFilterInit = false;
        }

        // Late-warp poses for the scanout-aware rotational reprojection:
        // the freshest tracker sample predicted to photon time at the top
        // scanline (scanout start) and the bottom one (a full refresh
        // later), each differenced against the unfiltered render pose and
        // applied to the filtered one. Routing only the measured
        // inter-sample rotation keeps the warp from reintroducing the
        // sensor noise the pose filter removes.
        Quat warpCamera = camera;
        Quat warpCameraEnd = camera;
        if (haveSample) {
            OrientationSample warpSample;
            if (tracker.buffer().latest(warpSample) &&
                (now.QuadPart - warpSample.qpcTicks) / ticksPerSecond < 0.1) {
                const double baseHorizon = predictMs / 1000.0 +
                    static_cast<double>(latchTime + target.pacer().latency() -
                        warpSample.qpcTicks) / ticksPerSecond;
                const double scanoutSeconds = 1.0 / refreshHz;
                const Quat unfilteredWarpStart = recenterInverse * computeView(
                    warpSample,
                    static_cast<float>(std::clamp(baseHorizon, 0.0, 0.05)));
                const Quat unfilteredWarpEnd = recenterInverse * computeView(
                    warpSample,
                    static_cast<float>(std::clamp(baseHorizon + scanoutSeconds, 0.0, 0.05)));
                warpCamera =
                    (camera * (lastCamera.conjugate() * unfilteredWarpStart)).normalized();
                warpCameraEnd =
                    (camera * (lastCamera.conjugate() * unfilteredWarpEnd)).normalized();
            }
        }

        haveRendered = true;
        lastCaptured = totalCaptured();
        lastRenderSeconds = seconds;

        renderer.render(
            target, camera, warpCamera, warpCameraEnd,
            options.verticalFovDeg * 3.14159265f / 180.0f,
            static_cast<float>(seconds), panelStorage);
        // The recorded image contains the warp reprojection, so the pose
        // logged alongside it is the warp pose, not the pre-warp render
        // pose: they are what the viewer actually saw.
        recorder.record(target, seconds, warpCamera, sample.orientation);
        target.present(latchTime);
        recorder.flush(target);
        ++statsFrames;
    }

    tracker.stop();
    std::cout << "IMU stream stopped: "
              << (tracker.stats().streamStopAcknowledged ? "yes" : "no") << "\n";
}

} // namespace

int glassdeskMain(int argc, wchar_t* argv[]) {
    // Physical-pixel coordinates are required: DXGI output rectangles are in
    // physical pixels, and DPI virtualization would move/scale the window off
    // the glasses on mixed-scaling systems like this handheld (150% internal).
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    wchar_t exePath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    g_exePath = exePath;

    Options options;
    if (!parseOptions(argc, argv, options) || options.help) {
        printUsage();
        return options.help ? 0 : 1;
    }
    // Command line wins over the persisted tray setting; with no explicit
    // flag the saved count rules, so the tray menu is the one control surface.
    if (!options.virtualCountSet) {
        options.virtualCount = loadSettings().virtualCount;
    }

    // Two instances would fight over the glasses display and the IMU. The
    // handle is held until the process exits.
    CreateMutexW(nullptr, FALSE, L"Local\\GlassDeskCompositor");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        std::cerr << "GlassDesk is already running\n";
        return 1;
    }
    SetConsoleCtrlHandler(consoleControlHandler, TRUE);

    // The tray lives on its own UI thread, where the modal menu can block
    // without freezing capture or rendering. The shell loop only posts it
    // status changes and never touches a menu.
    // First-run guidance: if the driver is missing and the prompt was never
    // shown, ask the tray to point at the one setup step that cannot be
    // discovered by accident. Shown once per install, never nagging again.
    {
        AppSettings settings = loadSettings();
        if (!settings.driverPromptShown &&
            VirtualDisplayBackend::enumerateOutputs().empty()) {
            settings.driverPromptShown = true;
            saveSettings(settings);
            g_driverPromptWanted = true;
        }
    }
    std::thread trayThread(trayThreadMain);
    // Every exit path - clean quit, rapid-failure bailout, exception - must
    // retire the tray thread or the process hangs with a joinable thread
    // destroyed. If a menu happens to be open the close lands when it
    // dismisses; that is the worst case and it is benign.
    struct TrayThreadJoiner {
        std::thread& thread;
        ~TrayThreadJoiner() {
            if (const HWND hwnd = g_trayHwnd.load()) {
                PostMessageW(hwnd, WM_CLOSE, 0, 0);
            }
            if (thread.joinable()) {
                thread.join();
            }
        }
    } trayJoiner{trayThread};
    // VirtualDisplayGuard only lives inside an active run(): quitting from
    // the parked state - or any exit that skips run() - would leave
    // still-attached workspace virtuals behind as true orphans, the same
    // invisible-monitor leak the guard exists to prevent. Sweep whatever
    // remains attached on every exit path; when an activation unwound
    // normally this finds nothing and costs one enumeration.
    struct VirtualSweepOnExit {
        ~VirtualSweepOnExit() {
            try {
                // Only outputs this application owns are detached: MttVDD is
                // a shared system resource, and sweeping everything attached
                // would destroy virtual monitors the user created by hand or
                // through another tool. Ownership survives in the marker file
                // even for instances that never ran an activation.
                const std::vector<std::wstring> owned = VirtualDisplayBackend::ownedOutputs();
                std::vector<std::wstring> attachedNames;
                for (const VirtualOutputInfo& info : VirtualDisplayBackend::enumerateOutputs()) {
                    if (info.attachedToDesktop &&
                        std::ranges::find(owned, info.deviceName) != owned.end()) {
                        attachedNames.push_back(info.deviceName);
                        VirtualDisplayBackend::stageDetach(info.deviceName);
                    }
                }
                if (attachedNames.empty() || !VirtualDisplayBackend::applyChanges()) {
                    return;
                }
                for (const std::wstring& name : attachedNames) {
                    VirtualDisplayBackend::unmarkOwned(name);
                }
            } catch (...) {
            }
        }
    } virtualSweep;
    g_virtualCount = options.virtualCount;
    bool trayShowsConnected = false;

    // Orphaned markers are reclaimed at startup, not on activation: a
    // relaunched-but-parked GlassDesk must still repair crash leftovers,
    // or leaked virtuals would persist as phantom monitors until the
    // glasses are next plugged in. Detaches are staged and applied once -
    // orphans arrive in bursts after a crash, and each unbatched apply is
    // a full desktop re-layout.
    {
        const auto orphans = VirtualDisplayBackend::orphanedOutputs();
        // DISPLAYn numbers are recycled across boots and driver states, so
        // a stale marker can name an output that is no longer virtual at
        // all. Only detach names that still enumerate as MttVDD outputs -
        // detaching by name alone could unseat a physical display that
        // recycled the number.
        std::vector<std::wstring> virtualNames;
        for (const VirtualOutputInfo& info : VirtualDisplayBackend::enumerateOutputs()) {
            virtualNames.push_back(info.deviceName);
        }
        bool stagedAny = false;
        for (const std::wstring& orphan : orphans) {
            if (std::ranges::find(virtualNames, orphan) != virtualNames.end()) {
                std::wcerr << L"releasing orphaned virtual display " << orphan << L"\n";
                stagedAny |= VirtualDisplayBackend::stageDetach(orphan);
            }
        }
        // Markers are only dropped once the detach commits: an unapplied
        // orphan stays tracked and gets retried on the next launch.
        if (!stagedAny || VirtualDisplayBackend::applyChanges()) {
            for (const std::wstring& orphan : orphans) {
                VirtualDisplayBackend::unmarkOwned(orphan);
            }
        }
    }

    std::printf("GlassDesk shell running. Tray icon active; plug in the glasses to start.\n");

    // Rapid-failure guard: a compositor that keeps dying within seconds of
    // starting is a bug or a broken machine state, not a hotplug cycle.
    int rapidFailures = 0;
    double failureWindowStart = 0.0;

    while (!g_quit) {
        if (!glassesPresent(options.outputName)) {
            if (trayShowsConnected) {
                trayShowsConnected = false;
                postTrayStatus(false);
            }
            // Parked: near-zero cost. Count changes persist and apply at the
            // next activation; recenter is meaningless without a wall. The
            // tray thread handles menus entirely on its own.
            const int pendingCount = g_pendingVirtualCount.exchange(-1);
            if (pendingCount >= 0) {
                const uint32_t targetCount = static_cast<uint32_t>(pendingCount);
                g_virtualCount = targetCount;
                AppSettings settings = loadSettings();
                settings.virtualCount = targetCount;
                saveSettings(settings);
            }
            g_recenterRequested = false;
            // The hotkeys are registered to this thread inside run() and
            // outlive the activation, but this loop never pumped messages:
            // Ctrl+Win+Esc was dead while parked and any queued WM_HOTKEY
            // stale-fired on the next activation. Pump here so quit works
            // and nothing leaks into the next compositor session.
            MSG parkedMessage{};
            while (PeekMessageW(&parkedMessage, nullptr, 0, 0, PM_REMOVE)) {
                if (parkedMessage.message == WM_HOTKEY &&
                    parkedMessage.wParam == kQuit) {
                    g_quit = true;
                }
                DispatchMessageW(&parkedMessage);
            }
            Sleep(150);
            continue;
        }

        if (!trayShowsConnected) {
            trayShowsConnected = true;
            postTrayStatus(true);
        }
        {
            // Readability guidance fires once per install, at the first
            // activation - the only moment it is actionable. Display scaling
            // is the dominant text-comfort lever (research D14) and no wall
            // setting substitutes for it.
            AppSettings settings = loadSettings();
            if (!settings.scalingPromptShown) {
                settings.scalingPromptShown = true;
                saveSettings(settings);
                g_scalingPromptWanted = true;
            }
        }
        const double activatedAt = static_cast<double>(GetTickCount64()) / 1000.0;
        try {
            run(options);
            break;  // clean return: quit was requested
        } catch (const GlassesDisconnected&) {
            std::printf("glasses disconnected; parking\n");
            continue;
        } catch (const std::exception& error) {
            std::cerr << "compositor stopped: " << error.what() << "\n";
            const double now = static_cast<double>(GetTickCount64()) / 1000.0;
            const bool rapid = now - activatedAt < 10.0;
            if (now - failureWindowStart > 60.0) {
                failureWindowStart = now;
                rapidFailures = 0;
            }
            if (rapid) {
                ++rapidFailures;
            }
            if (rapidFailures >= 3) {
                std::cerr << "compositor keeps failing; stopping. See the log.\n";
                return 1;
            }
            Sleep(1000);
        }
    }
    return 0;
}

// The product is a background tray application: WINDOWS subsystem, so no
// console window ever flashes when launched from Explorer or autostart.
// --console reattaches to the parent terminal for development; otherwise
// diagnostics go to the log file in the data directory.
int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);

    bool wantsConsole = false;
    for (int i = 1; i < argc; ++i) {
        if (std::wstring(argv[i]) == L"--console") {
            wantsConsole = true;
        }
    }
    if (wantsConsole && AttachConsole(ATTACH_PARENT_PROCESS)) {
        FILE* unused = nullptr;
        freopen_s(&unused, "CONOUT$", "w", stdout);
        freopen_s(&unused, "CONOUT$", "w", stderr);
    } else if (!wantsConsole) {
        // The log must be readable while the compositor is alive - a log
        // that locks out readers is useless for diagnosing a running system.
        // CRT freopen opens without read sharing, so the file is opened with
        // FILE_SHARE_READ explicitly and welded onto stdout/stderr handles.
        // GUI-subsystem launches without a console (Explorer, autostart)
        // give the CRT streams no valid fd at all, and _dup2 then fails
        // silently with EBADF - logging was dead for exactly the launches
        // that matter. Priming each stream with NUL first hands it a real
        // fd for _dup2 to replace.
        if (_fileno(stdout) < 0) {
            FILE* nulStream = nullptr;
            freopen_s(&nulStream, "NUL", "w", stdout);
        }
        if (_fileno(stderr) < 0) {
            FILE* nulStream = nullptr;
            freopen_s(&nulStream, "NUL", "w", stderr);
        }
        const std::wstring logPath = glassdesk::settingsDirectory() + L"\\glassdesk.log";
        const HANDLE logHandle = CreateFileW(logPath.c_str(), GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL, nullptr);
        if (logHandle != INVALID_HANDLE_VALUE) {
            const int logFd = _open_osfhandle(reinterpret_cast<intptr_t>(logHandle), _O_TEXT);
            if (logFd >= 0) {
                _dup2(logFd, _fileno(stdout));
                _dup2(logFd, _fileno(stderr));
                _close(logFd);
            }
        }
    }
    // The compositor is long-running and usually inspected while alive:
    // line-buffer both streams so the log is meaningful in real time
    // instead of everything sitting in the CRT buffer until exit.
    setvbuf(stdout, nullptr, _IONBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);

    const int result = glassdeskMain(argc, argv);
    LocalFree(argv);
    return result;
}
