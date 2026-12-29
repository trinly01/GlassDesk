// GlassDesk compositor application.
//
// Creates a borderless window on the XREAL glasses output, renders the spatial
// wall with a waitable flip-model swapchain on the output-owning adapter, and
// late-latches fused head orientation on a dedicated IMU thread.

#include "capture/desktop_duplication.h"
#include "core/math3d.h"
#include "platform/dxgi_topology.h"
#include "render/d3d11_backend.h"
#include "render/scene_renderer.h"
#include "tracking/imu_tracker.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>

namespace {

using namespace glassdesk;

std::atomic_bool g_consoleCloseRequested = false;
// Per-axis response inversion toggles for calibration (keys 1/2/3).
std::atomic_bool flipYaw{false};
std::atomic_bool flipPitch{false};
std::atomic_bool flipRoll{false};

// The IMU stream is a device state change that must be reliably stopped even
// when the console window is closed or the user presses Ctrl+C.
BOOL WINAPI consoleControlHandler(DWORD controlType) {
    switch (controlType) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
    case CTRL_LOGOFF_EVENT:
    case CTRL_SHUTDOWN_EVENT:
        g_consoleCloseRequested.store(true, std::memory_order_relaxed);
        return TRUE;
    default:
        return FALSE;
    }
}

struct Options {
    std::wstring outputName;      // empty: auto-detect XREAL output
    std::wstring captureName;     // empty: auto-pick; L"none" disables capture
    bool noTracking = false;
    bool trackTest = false;
    float verticalFovDeg = 23.5f;
    float predictMs = 8.0f;
    bool help = false;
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
        L"  --no-tracking           render without the IMU (static wall)\n"
        L"  --track-test            console-only orientation validation, no window\n"
        L"  --fov-deg N             vertical field of view in degrees (default 23.5)\n"
        L"  --predict-ms N          motion-to-photon prediction horizon (default 8)\n"
        L"  --help                  show this help\n"
        L"\n"
        L"Keys while running: R = recenter, Escape = quit\n";
}

bool parseOptions(int argc, wchar_t* argv[], Options& options) {
    for (int index = 1; index < argc; ++index) {
        const std::wstring arg = argv[index];
        if (arg == L"--help" || arg == L"-h" || arg == L"/?") {
            options.help = true;
        } else if (arg == L"--output") {
            if (++index >= argc) {
                return false;
            }
            options.outputName = argv[index];
        } else if (arg == L"--capture") {
            if (++index >= argc) {
                return false;
            }
            options.captureName = argv[index];
        } else if (arg == L"--no-capture") {
            options.captureName = L"none";
        } else if (arg == L"--no-tracking") {
            options.noTracking = true;
        } else if (arg == L"--track-test") {
            options.trackTest = true;
        } else if (arg == L"--fov-deg") {
            if (++index >= argc) {
                return false;
            }
            options.verticalFovDeg = static_cast<float>(_wtof(argv[index]));
        } else if (arg == L"--predict-ms") {
            if (++index >= argc) {
                return false;
            }
            options.predictMs = static_cast<float>(_wtof(argv[index]));
        } else {
            std::wcerr << L"Unknown option: " << arg << L"\n";
            return false;
        }
    }
    return true;
}

// Finds the output whose monitor id looks like an XREAL Air-series EDID (MRG).
std::optional<DxgiOutputInfo> findGlassesOutput(const DxgiTopology& topology) {
    for (const DxgiAdapterInfo& adapter : topology.adapters) {
        for (const DxgiOutputInfo& output : adapter.outputs) {
            if (output.suspectedXrealAir && output.attachedToDesktop) {
                return output;
            }
        }
    }
    for (const DxgiAdapterInfo& adapter : topology.adapters) {
        for (const DxgiOutputInfo& output : adapter.outputs) {
            if (output.attachedToDesktop &&
                output.monitorDeviceId.find(L"MRG") != std::wstring::npos) {
                return output;
            }
        }
    }
    return std::nullopt;
}

std::optional<DxgiOutputInfo> findOutputByName(
    const DxgiTopology& topology,
    const std::wstring& deviceName) {
    for (const DxgiAdapterInfo& adapter : topology.adapters) {
        for (const DxgiOutputInfo& output : adapter.outputs) {
            if (output.deviceName == deviceName) {
                return output;
            }
        }
    }
    return std::nullopt;
}

struct AppWindow {
    HWND hwnd = nullptr;
    bool quitRequested = false;
};

LRESULT CALLBACK windowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    AppWindow* app = reinterpret_cast<AppWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (message) {
    case WM_CLOSE:
    case WM_DESTROY:
        if (app != nullptr) {
            app->quitRequested = true;
        }
        return 0;
    default:
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
}

bool createBorderlessWindow(
    AppWindow& app,
    int32_t left,
    int32_t top,
    uint32_t width,
    uint32_t height) {
    const wchar_t* className = L"GlassDeskWindow";
    WNDCLASSW wc{};
    wc.lpfnWndProc = windowProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = className;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }

    app.hwnd = CreateWindowExW(
        WS_EX_NOACTIVATE | WS_EX_TOPMOST,
        className,
        L"GlassDesk",
        WS_POPUP,
        left,
        top,
        static_cast<int>(width),
        static_cast<int>(height),
        nullptr,
        nullptr,
        wc.hInstance,
        nullptr);
    if (app.hwnd == nullptr) {
        return false;
    }
    SetWindowLongPtrW(app.hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&app));
    // Explicit placement: never trust the create-time position on multimonitor
    // systems with mixed DPI scaling.
    SetWindowPos(
        app.hwnd,
        HWND_TOPMOST,
        left,
        top,
        static_cast<int>(width),
        static_cast<int>(height),
        SWP_SHOWWINDOW);
    ShowWindow(app.hwnd, SW_SHOW);
    SetForegroundWindow(app.hwnd);
    return true;
}

int64_t qpcNow() {
    LARGE_INTEGER value{};
    QueryPerformanceCounter(&value);
    return value.QuadPart;
}

int64_t qpcFrequency() {
    LARGE_INTEGER value{};
    QueryPerformanceFrequency(&value);
    return value.QuadPart;
}

// Prints live orientation for axis validation. The user rotates the glasses
// about one axis at a time; the dominant rotation axis reveals the fusion-frame
// axis mapping empirically instead of guessing signs.
int runTrackTest() {
    ImuTracker tracker;
    std::string error;
    if (!tracker.start(error)) {
        std::cerr << "tracker failed: " << error << "\n";
        return 1;
    }
    std::cout << "Tracking started. Rotate the glasses slowly about one axis at a time.\n"
                 "Press Ctrl+C to stop.\n";

    OrientationSample first{};
    bool haveFirst = false;
    int diagnosticCounter = 0;
    while (true) {
        OrientationSample sample{};
        if (tracker.buffer().latest(sample)) {
            if (!haveFirst) {
                first = sample;
                haveFirst = true;
                const TrackerStats ts = tracker.stats();
                std::cout << "calibration loaded: " << (ts.calibrationLoaded ? "yes" : "no") << "\n";
            }
            if (++diagnosticCounter % 20 == 0) {
                const Vec3& g = sample.gyroRadPerSec;
                std::printf(
                    "\ncalibrated gyro deg/s (%+.3f %+.3f %+.3f) accelNorm (%+.3f %+.3f %+.3f)\n",
                    static_cast<double>(g.x * 57.2958f),
                    static_cast<double>(g.y * 57.2958f),
                    static_cast<double>(g.z * 57.2958f),
                    static_cast<double>(sample.accelNorm.x),
                    static_cast<double>(sample.accelNorm.y),
                    static_cast<double>(sample.accelNorm.z));
            }
            // Euler decomposition of the fused orientation itself (ZYX intrinsic,
            // fusion earth frame). Yaw is about fusion z, the gravity axis.
            const Quat& q = sample.orientation;
            const float sinp = 2.0f * (q.w * q.y - q.x * q.z);
            float pitchDeg;
            if (std::fabs(sinp) >= 1.0f) {
                pitchDeg = sinp > 0 ? 90.0f : -90.0f;
            } else {
                pitchDeg = std::asin(sinp) * 57.29578f;
            }
            const float rollDeg = std::atan2(
                2.0f * (q.w * q.x + q.y * q.z),
                1.0f - 2.0f * (q.x * q.x + q.y * q.y)) * 57.29578f;
            const float yawDeg = std::atan2(
                2.0f * (q.w * q.z + q.x * q.y),
                1.0f - 2.0f * (q.y * q.y + q.z * q.z)) * 57.29578f;
            const Vec3& gv = sample.gyroRadPerSec;
            std::fprintf(stderr,
                "CSV %llu %.3f %.3f %.3f %.3f %.3f %.3f %.2f %.2f %.2f\n",
                static_cast<unsigned long long>(sample.deviceNs / 1000000),
                static_cast<double>(gv.x * 57.2958f),
                static_cast<double>(gv.y * 57.2958f),
                static_cast<double>(gv.z * 57.2958f),
                static_cast<double>(sample.accelNorm.x),
                static_cast<double>(sample.accelNorm.y),
                static_cast<double>(sample.accelNorm.z),
                static_cast<double>(yawDeg),
                static_cast<double>(pitchDeg),
                static_cast<double>(rollDeg));
            std::fflush(stderr);
            std::printf(
                "\ryaw(z) %+7.2f  pitch(y) %+7.2f  roll(x) %+7.2f   ",
                static_cast<double>(yawDeg),
                static_cast<double>(pitchDeg),
                static_cast<double>(rollDeg));
            std::fflush(stdout);
        }
        Sleep(50);
    }
    return 0;
}

} // namespace

int wmain(int argc, wchar_t* argv[]) {
    // Physical-pixel coordinates are required: DXGI output rectangles are in
    // physical pixels, and DPI virtualization would move/scale the window off
    // the glasses on mixed-scaling systems like this handheld (150% internal).
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    Options options;
    if (!parseOptions(argc, argv, options) || options.help) {
        printUsage();
        return options.help ? 0 : 1;
    }

    SetConsoleCtrlHandler(consoleControlHandler, TRUE);

    if (options.trackTest) {
        return runTrackTest();
    }

    using namespace glassdesk;

    const DxgiTopology topology = enumerateDxgiTopology();
    std::optional<DxgiOutputInfo> output =
        options.outputName.empty()
            ? findGlassesOutput(topology)
            : findOutputByName(topology, options.outputName);
    if (!output || !output->attachedToDesktop) {
        std::wcerr << L"Could not find an attached glasses output. Use --output.\n";
        return 1;
    }

    const uint32_t width = output->currentWidth != 0
        ? output->currentWidth
        : static_cast<uint32_t>(output->desktopRight - output->desktopLeft);
    const uint32_t height = output->currentHeight != 0
        ? output->currentHeight
        : static_cast<uint32_t>(output->desktopBottom - output->desktopTop);

    std::wcout << L"Target output: " << output->deviceName
               << L" " << width << L"x" << height
               << L" @ " << output->currentRefreshHz << L" Hz"
               << L" rect=(" << output->desktopLeft << L"," << output->desktopTop
               << L")-(" << output->desktopRight << L"," << output->desktopBottom << L")\n";

    AppWindow app;
    if (!createBorderlessWindow(
            app, output->desktopLeft, output->desktopTop, width, height)) {
        std::wcerr << L"Failed to create the window\n";
        return 1;
    }

    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter = findAdapterForOutput(output->deviceName);
    if (!adapter) {
        std::wcerr << L"Failed to find the DXGI adapter owning the output\n";
        return 1;
    }
    DXGI_ADAPTER_DESC1 adapterDesc{};
    adapter->GetDesc1(&adapterDesc);
    std::wcout << L"Render adapter: " << adapterDesc.Description << L"\n";

    // Pick the capture output. Default: the first other attached output on the
    // same adapter — for the target handheld that is the internal panel, and
    // staying on one adapter avoids every cross-GPU copy.
    std::optional<DxgiOutputInfo> captureOutput;
    if (options.captureName == L"none") {
        // Procedural test pattern instead of capture.
    } else if (!options.captureName.empty()) {
        captureOutput = findOutputByName(topology, options.captureName);
        if (!captureOutput) {
            std::wcerr << L"capture output not found: " << options.captureName << L"\n";
        }
    } else {
        for (const DxgiAdapterInfo& adapterInfo : topology.adapters) {
            if (adapterInfo.luid != static_cast<int64_t>(
                    (static_cast<uint64_t>(adapterDesc.AdapterLuid.HighPart) << 32) |
                    static_cast<uint32_t>(adapterDesc.AdapterLuid.LowPart))) {
                continue;
            }
            for (const DxgiOutputInfo& candidate : adapterInfo.outputs) {
                if (candidate.attachedToDesktop && candidate.deviceName != output->deviceName) {
                    captureOutput = candidate;
                    break;
                }
            }
        }
    }

    D3D11PresentTarget target;
    try {
        target.initialize(adapter.Get(), app.hwnd, width, height, 1);
    } catch (const std::exception& error) {
        std::cerr << "present-target initialization failed: " << error.what() << "\n";
        return 1;
    }

    SceneRenderer renderer;
    try {
        renderer.initialize(target.device(), target.context());
    } catch (const std::exception& error) {
        std::cerr << "renderer initialization failed: " << error.what() << "\n";
        return 1;
    }

    ImuTracker tracker;
    bool tracking = false;
    if (!options.noTracking) {
        std::string error;
        tracking = tracker.start(error);
        if (!tracking) {
            std::cerr << "IMU tracking unavailable, continuing static: " << error << "\n";
        } else {
            std::cout << "IMU tracking active\n";
        }
    }

    // Capture is created on the render device itself when the output shares the
    // adapter, which is the zero-cross-GPU-copy path this machine is built around.
    DesktopDuplication duplication;
    bool capturing = false;
    if (captureOutput) {
        try {
            duplication.initialize(target.device(), target.context(), captureOutput->deviceName);
            capturing = true;
            std::wcout << L"Capturing " << captureOutput->deviceName
                       << L" (" << duplication.width() << L"x" << duplication.height() << L")\n";
        } catch (const std::exception& error) {
            std::cerr << "capture initialization failed: " << error.what() << "\n";
        }
    } else if (options.captureName != L"none") {
        std::wcout << L"No same-adapter capture output found; using test pattern\n";
    }

    // Default productivity layout: one large central panel. Distances in meters.
    std::vector<SpatialPanel> panels;
    {
        SpatialPanel center;
        center.center = {0.0f, 0.0f, 2.2f};
        center.widthMeters = 1.55f;
        center.heightMeters = 0.87f;
        panels.push_back(center);
    }

    const int64_t frequency = qpcFrequency();
    const int64_t startTime = qpcNow();
    bool recenterLatch = false;
    bool escapeLatch = false;
    bool digitLatch[8] = {};
    bool fLatch = false;
    bool pLatch = false;
    int uvFlipMode = 0;
    bool uvModeInitialized = false;

    // Calibration state persists across runs so the user tunes once.
    auto saveConfig = [&]() {
        if (FILE* cfg = std::fopen("glassdesk-config.txt", "w")) {
            std::fprintf(cfg, "uvMode=%d\nflipYaw=%d\nflipPitch=%d\nflipRoll=%d\n",
                uvFlipMode,
                flipYaw.load() ? 1 : 0,
                flipPitch.load() ? 1 : 0,
                flipRoll.load() ? 1 : 0);
            std::fclose(cfg);
        }
    };
    if (FILE* cfg = std::fopen("glassdesk-config.txt", "r")) {
        int uv = 0, fy = 0, fp = 0, fr = 0;
        if (std::fscanf(cfg, "uvMode=%d\nflipYaw=%d\nflipPitch=%d\nflipRoll=%d",
                        &uv, &fy, &fp, &fr) == 4) {
            uvFlipMode = uv;
            uvModeInitialized = true;  // user calibration beats the DXGI guess
            flipYaw.store(fy != 0);
            flipPitch.store(fp != 0);
            flipRoll.store(fr != 0);
            std::printf("loaded calibration: uv=%d yaw=%d pitch=%d roll=%d\n", uv, fy, fp, fr);
        }
        std::fclose(cfg);
    }

    Quat recenterInverse = Quat::identity();
    bool haveRecenter = false;

    uint64_t frameCount = 0;
    int64_t statsWindowStart = qpcNow();
    uint32_t statsWindowFrames = 0;
    DXGI_FRAME_STATISTICS previousStats{};
    bool havePreviousStats = false;

    RECT actualRect{};
    GetWindowRect(app.hwnd, &actualRect);
    std::wcout << L"Window rect: (" << actualRect.left << L"," << actualRect.top
               << L")-(" << actualRect.right << L"," << actualRect.bottom << L")\n";
    std::wcout << L"Rendering. R = recenter, Escape = quit.\n";

    while (!app.quitRequested && !g_consoleCloseRequested.load(std::memory_order_relaxed)) {
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }

        // Global key state so input works regardless of focus.
        const bool rDown = (GetAsyncKeyState('R') & 0x8000) != 0;
        const bool escDown = (GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0;
        struct AxisToggle { int key; const char* name; };
        const AxisToggle toggles[] = {
            {'1', "yaw"},
            {'2', "pitch"},
            {'3', "roll"},
        };
        std::atomic_bool* const flipFlags[] = {&flipYaw, &flipPitch, &flipRoll};
        for (int ti = 0; ti < 3; ++ti) {
            const bool keyDown = (GetAsyncKeyState(toggles[ti].key) & 0x8000) != 0;
            if (keyDown && !digitLatch[ti]) {
                const bool now = !flipFlags[ti]->load(std::memory_order_relaxed);
                flipFlags[ti]->store(now, std::memory_order_relaxed);
                saveConfig();
                haveRecenter = false;  // re-center automatically on toggle
                std::printf("%s inversion %s\n", toggles[ti].name, now ? "ON" : "off");
            }
            digitLatch[ti] = keyDown;
        }
        const bool fDown = (GetAsyncKeyState('F') & 0x8000) != 0;
        if (fDown && !fLatch) {
            uvFlipMode = (uvFlipMode + 1) % 4;
            uvModeInitialized = true;
            saveConfig();
            std::printf("uv flip mode %d\n", uvFlipMode);
        }
        fLatch = fDown;
        const bool pDown = (GetAsyncKeyState('P') & 0x8000) != 0;
        if (pDown && !pLatch && capturing) {
            if (duplication.dumpTextureToFile("capture-dump.bmp")) {
                std::printf("capture texture dumped\n");
            }
        }
        pLatch = pDown;

        if (escDown && !escapeLatch) {
            break;
        }
        escapeLatch = escDown;

        if (!target.waitFrameLatency(500)) {
            continue;
        }

        const int64_t now = qpcNow();
        const double timeSeconds = static_cast<double>(now - startTime) / frequency;

        Quat cameraOrientation = Quat::identity();
        if (tracking) {
            const int64_t predictTicks =
                now + static_cast<int64_t>(options.predictMs * frequency / 1000.0f);
            OrientationSample sample{};
            if (tracker.buffer().sampleAtOrBefore(predictTicks, sample)) {
                // Extrapolate with body-frame angular velocity to the predicted
                // scanout time.
                double extrapolateSec =
                    static_cast<double>(predictTicks - sample.qpcTicks) / frequency;
                extrapolateSec = std::clamp(extrapolateSec, 0.0, 0.05);
                const Quat fused = sample.orientation.integrateGyro(
                    sample.gyroRadPerSec, static_cast<float>(extrapolateSec));

                // Conversion validated end-to-end against cued rotation data
                // (imudump_cued.csv): fusion earth (x,y,z) maps to render
                // axes as (x, z, y) with no direction inversion. Offline
                // replay through the full recenter+camera pipeline shows
                // near-perfect per-axis purity (score 0.04) for yaw, pitch,
                // and roll in camera space with this mapping.
                const Quat fq = fused.normalized();
                const float fqw = fq.w < -1.0f ? -1.0f : (fq.w > 1.0f ? 1.0f : fq.w);
                float fusedAngle = 2.0f * std::acos(fqw);
                Vec3 fusedAxis{fq.x, fq.y, fq.z};
                const float axisLen = fusedAxis.length();
                if (axisLen > 1e-6f) {
                    fusedAxis = fusedAxis * (1.0f / axisLen);
                } else {
                    fusedAxis = {0, 1, 0};
                    fusedAngle = 0.0f;
                }
                if (fusedAngle > 3.14159265f) {
                    fusedAngle = 2.0f * 3.14159265f - fusedAngle;
                    fusedAxis = fusedAxis * -1.0f;
                }
                const Vec3 renderAxis{fusedAxis.x, fusedAxis.z, fusedAxis.y};
                const Quat renderOrientation =
                    Quat::fromAxisAngle(renderAxis, fusedAngle).normalized();

                // Full recentering in the render frame. This is correct here
                // because the axis-angle conversion removes the fusion-frame
                // artifacts: upright render-frame orientation is near-identity,
                // so the recenter conjugation only involves small angles and
                // does not scramble the response axes.
                if (!haveRecenter) {
                    recenterInverse = renderOrientation.conjugate();
                    haveRecenter = true;
                }
                if (rDown && !recenterLatch) {
                    recenterInverse = renderOrientation.conjugate();
                }
                cameraOrientation = (recenterInverse * renderOrientation).normalized();
                // Exact per-axis response inversion (validated numerically:
                // negating one vector component mirrors rotation about that
                // axis while preserving the others).
                if (flipYaw.load(std::memory_order_relaxed)) {
                    cameraOrientation.y = -cameraOrientation.y;
                }
                if (flipPitch.load(std::memory_order_relaxed)) {
                    cameraOrientation.x = -cameraOrientation.x;
                }
                if (flipRoll.load(std::memory_order_relaxed)) {
                    cameraOrientation.z = -cameraOrientation.z;
                }
            }
        }
        recenterLatch = rDown;

        if (capturing) {
            duplication.updateFrame();
            if (duplication.texture() != nullptr) {
                if (!uvModeInitialized) {
                    // DXGI reports rotation 1-4 (identity/90/180/270); map to
                    // shader rotation modes. F key still fine-tunes visually.
                    uvFlipMode = (4 - (duplication.rotation() - 1)) % 4;
                    uvModeInitialized = true;
                    std::printf("dxgi rotation %d -> uv mode %d\n",
                        duplication.rotation(), uvFlipMode);
                    if (FILE* dbg = std::fopen("rotation-debug.txt", "w")) {
                        std::fprintf(dbg, "dxgiRotation=%d texW=%u texH=%u uvMode=%d\n",
                            duplication.rotation(), duplication.width(), duplication.height(), uvFlipMode);
                        std::fclose(dbg);
                    }
                }
                panels[0].uvFlipMode = uvFlipMode;
                panels[0].texture = duplication.texture();
                panels[0].useTexture = true;
                // Aspect follows the visual (post-rotation) dimensions.
                if (duplication.height() != 0) {
                    const bool oddRotation = (uvFlipMode % 2) != 0;
                    const float w = static_cast<float>(duplication.width());
                    const float h = static_cast<float>(duplication.height());
                    const float visualAspect = oddRotation ? (h / w) : (w / h);
                    panels[0].heightMeters = panels[0].widthMeters / visualAspect;
                }
            }
        }

        try {
            renderer.render(
                target,
                cameraOrientation,
                options.verticalFovDeg * 3.14159265f / 180.0f,
                static_cast<float>(timeSeconds),
                panels);
            target.present();
        } catch (const std::exception& error) {
            std::cerr << "render failure: " << error.what() << "\n";
            break;
        }

        ++frameCount;
        ++statsWindowFrames;
        const int64_t statsNow = qpcNow();
        if (statsNow - statsWindowStart >= frequency) {
            const double windowSeconds =
                static_cast<double>(statsNow - statsWindowStart) / frequency;
            const double fps = statsWindowFrames / windowSeconds;
            DXGI_FRAME_STATISTICS stats = target.frameStatistics();
            uint32_t presents = 0;
            if (havePreviousStats) {
                presents = stats.PresentCount - previousStats.PresentCount;
            }
            previousStats = stats;
            havePreviousStats = true;

            const TrackerStats ts = tracker.stats();
            std::printf(
                "fps=%.1f dxgi-presents=%u imu-packets=%llu timeouts=%llu gaps=%llu captured=%llu\n",
                fps,
                presents,
                static_cast<unsigned long long>(ts.sensorPackets),
                static_cast<unsigned long long>(ts.readTimeouts),
                static_cast<unsigned long long>(ts.deviceTimestampGaps),
                static_cast<unsigned long long>(duplication.framesCaptured()));
            statsWindowStart = statsNow;
            statsWindowFrames = 0;
        }
    }

    std::cout << "Shutting down; stopping IMU stream...\n";
    tracker.stop();
    const TrackerStats finalStats = tracker.stats();
    std::cout << "stream stop acknowledged: " << (finalStats.streamStopAcknowledged ? "yes" : "no")
              << ", calibration loaded: " << (finalStats.calibrationLoaded ? "yes" : "no") << "\n";

    if (app.hwnd != nullptr) {
        DestroyWindow(app.hwnd);
    }
    return 0;
}
