#include "core/protocol.h"
#include "hid/xreal_device.h"
#include "platform/dxgi_topology.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <iomanip>
#include <iostream>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <windows.h>

namespace {

using glassdesk::HidDeviceInfo;

std::atomic_bool g_stopRequested = false;

BOOL WINAPI consoleControlHandler(DWORD controlType) {
    switch (controlType) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
    case CTRL_LOGOFF_EVENT:
    case CTRL_SHUTDOWN_EVENT:
        g_stopRequested.store(true, std::memory_order_relaxed);
        return TRUE;
    default:
        return FALSE;
    }
}

std::wstring asciiWide(std::string_view value) {
    std::wstring result;
    result.reserve(value.size());
    for (const unsigned char ch : value) {
        result.push_back(static_cast<wchar_t>(ch));
    }
    return result;
}

std::wstring nonEmpty(const std::wstring& value) {
    return value.empty() ? L"<empty>" : value;
}

std::string hexBytes(std::span<const uint8_t> bytes) {
    std::ostringstream output;
    output << std::hex << std::setfill('0');
    for (const uint8_t byte : bytes) {
        output << std::setw(2) << static_cast<unsigned>(byte) << ' ';
    }
    return output.str();
}

void printUsage() {
    std::wcout <<
        L"GlassDesk hardware probe\n"
        L"\n"
        L"Usage:\n"
        L"  glassdesk-probe [--query-mcu] [--stream-imu] [--seconds N] [--read-calibration]\n"
        L"\n"
        L"Default mode is passive enumeration only. It does not write to the glasses.\n"
        L"\n"
        L"Options:\n"
        L"  --query-mcu          send read-only display-mode and glass-ID queries\n"
        L"  --show-identifiers   print full hardware identifiers instead of masked forms\n"
        L"  --stream-imu         explicitly start IMU streaming, measure it, then stop it\n"
        L"  --seconds N          streaming duration in seconds (default 5, max 300)\n"
        L"  --read-calibration   while streaming is explicitly enabled, read calibration first\n"
        L"  --help               show this help\n"
        L"\n"
        L"Safety: --stream-imu is state-changing. It is never enabled by default.\n";
}

struct Options {
    bool queryMcu = false;
    bool showIdentifiers = false;
    bool streamImu = false;
    bool readCalibration = false;
    uint32_t seconds = 5;
    bool help = false;
};

bool parseUInt(const wchar_t* text, uint32_t& value) {
    wchar_t* end = nullptr;
    const unsigned long parsed = std::wcstoul(text, &end, 10);
    if (end == text || *end != L'\0' || parsed > 300) {
        return false;
    }
    value = static_cast<uint32_t>(parsed);
    return true;
}

bool parseOptions(int argc, wchar_t* argv[], Options& options) {
    for (int index = 1; index < argc; ++index) {
        const std::wstring argument = argv[index];
        if (argument == L"--help" || argument == L"-h" || argument == L"/?") {
            options.help = true;
        } else if (argument == L"--query-mcu") {
            options.queryMcu = true;
        } else if (argument == L"--show-identifiers") {
            options.showIdentifiers = true;
        } else if (argument == L"--stream-imu") {
            options.streamImu = true;
        } else if (argument == L"--read-calibration") {
            options.readCalibration = true;
        } else if (argument == L"--seconds") {
            if (++index >= argc || !parseUInt(argv[index], options.seconds) || options.seconds == 0) {
                std::wcerr << L"Invalid --seconds value\n";
                return false;
            }
        } else {
            std::wcerr << L"Unknown argument: " << argument << L"\n";
            return false;
        }
    }

    if (options.readCalibration && !options.streamImu) {
        std::wcerr << L"--read-calibration requires --stream-imu because the read sequence changes streaming state\n";
        return false;
    }
    return true;
}

std::wstring maskHidDevicePath(const std::wstring& path) {
    // HID paths have the shape \\?\hid#vid_...&mi_XX#INSTANCE#GUID.
    // The instance section can encode a device serial or stable per-unit identifier.
    const size_t firstHash = path.find(L'#');
    if (firstHash == std::wstring::npos) {
        return L"<masked>";
    }
    const size_t secondHash = path.find(L'#', firstHash + 1);
    if (secondHash == std::wstring::npos) {
        return path;
    }
    const size_t thirdHash = path.find(L'#', secondHash + 1);
    if (thirdHash == std::wstring::npos) {
        return path.substr(0, secondHash + 1) + L"<masked-instance>";
    }
    return path.substr(0, secondHash + 1) + L"<masked-instance>" + path.substr(thirdHash);
}

void printHidTopology(const std::vector<HidDeviceInfo>& devices, const glassdesk::XrealHidTopology& xreal, bool showIdentifiers) {
    std::wcout << L"\n== HID topology ==\n";
    std::wcout << L"HID device nodes: " << devices.size() << L"\n";

    if (xreal.devices.empty()) {
        std::wcout << L"XREAL Air 2 Pro HID (VID 3318/PID 0432): NOT FOUND\n";
        std::wcout << L"Interpretation: video may still work, but tracking/control USB data is unavailable.\n";
        std::wcout << L"Check cable orientation/contact, USB-data capability, and USB-audio versus DP-audio mode.\n";
        return;
    }

    std::wcout << L"XREAL Air 2 Pro HID nodes: " << xreal.devices.size() << L"\n";
    for (const HidDeviceInfo& device : xreal.devices) {
        std::wcout << L"- ";
        if (device.interfaceNumber) {
            std::wcout << L"interface " << *device.interfaceNumber;
        } else {
            std::wcout << L"interface <unknown>";
        }
        std::wcout << L" usagePage=0x" << std::hex << std::setw(4) << std::setfill(L'0') << device.usagePage
                   << L" usage=0x" << std::setw(4) << device.usage << std::dec
                   << L" in/out/feature=" << device.inputReportByteLength << L"/"
                   << device.outputReportByteLength << L"/" << device.featureReportByteLength
                   << L" product=" << nonEmpty(device.product) << L"\n";
        std::wcout << L"  path: " << (showIdentifiers ? device.path : maskHidDevicePath(device.path)) << L"\n";
        if (!device.openSucceeded) {
            std::wcout << L"  open for capability query failed, error " << device.openError << L"\n";
        }
    }

    std::wcout << L"IMU interface 3: " << (xreal.imu ? L"FOUND" : L"MISSING") << L"\n";
    std::wcout << L"MCU interface 4: " << (xreal.mcu ? L"FOUND" : L"MISSING") << L"\n";
}

std::wstring describeDisplayMode(uint8_t mode) {
    switch (mode) {
    case 1: return L"mirror 60 Hz";
    case 3: return L"side-by-side 60 Hz";
    case 4: return L"side-by-side 72 Hz";
    case 5: return L"mirror 72 Hz";
    case 8: return L"half side-by-side 60 Hz";
    case 9: return L"side-by-side 90 Hz";
    case 10: return L"mirror 90 Hz";
    case 11: return L"mirror 120 Hz";
    default: return L"unknown";
    }
}

std::string maskIdentifier(const std::string& text) {
    if (text.size() <= 4) {
        return std::string(text.size(), '*');
    }
    return text.substr(0, 2) + std::string(text.size() - 4, '*') + text.substr(text.size() - 2);
}

void queryMcu(const glassdesk::XrealHidTopology& xreal, bool showIdentifiers) {
    std::wcout << L"\n== MCU read-only queries ==\n";
    if (!xreal.mcu) {
        std::wcout << L"Skipped: MCU interface not found.\n";
        return;
    }

    glassdesk::XrealMcuChannel mcu(*xreal.mcu);
    const glassdesk::McuPacket displayMode = mcu.runCommand(glassdesk::kMcuCommandReadDisplayMode);
    std::wcout << L"Display mode raw reply: " << asciiWide(hexBytes(displayMode.data)) << L"\n";
    if (displayMode.data.size() >= 2) {
        std::wcout << L"Display mode status=" << static_cast<unsigned>(displayMode.data[0])
                   << L" value=" << static_cast<unsigned>(displayMode.data[1])
                   << L" (" << describeDisplayMode(displayMode.data[1]) << L")\n";
    }

    const glassdesk::McuPacket glassId = mcu.runCommand(glassdesk::kMcuCommandReadGlassId);
    if (showIdentifiers) {
        std::wcout << L"Glass ID raw reply: " << asciiWide(hexBytes(glassId.data)) << L"\n";
    } else {
        std::wcout << L"Glass ID raw reply: <masked, " << glassId.data.size() << L" bytes>" << L"\n";
    }
    if (glassId.data.size() > 1) {
        std::string text;
        for (size_t index = 1; index < glassId.data.size(); ++index) {
            const uint8_t ch = glassId.data[index];
            text.push_back(ch >= 32 && ch < 127 ? static_cast<char>(ch) : '.');
        }
        std::wcout << L"Glass ID printable form: "
                   << asciiWide(showIdentifiers ? text : maskIdentifier(text))
                   << (showIdentifiers ? L"" : L" (masked; use --show-identifiers for full value)") << L"\n";
    }
}

void printDxgiTopology() {
    std::wcout << L"\n== DXGI/display topology ==\n";
    const glassdesk::DxgiTopology topology = glassdesk::enumerateDxgiTopology(true);
    if (topology.adapters.empty()) {
        std::wcout << L"No DXGI adapters found.\n";
        return;
    }

    bool foundSuspectedXreal = false;
    for (const glassdesk::DxgiAdapterInfo& adapter : topology.adapters) {
        std::wcout << L"Adapter " << adapter.index << L": " << adapter.description
                   << L" vendor=0x" << std::hex << std::setw(4) << std::setfill(L'0') << adapter.vendorId
                   << L" device=0x" << std::setw(4) << adapter.deviceId << std::dec
                   << L" LUID=" << adapter.luid
                   << L" dedicatedVRAM=" << (adapter.dedicatedVideoMemoryBytes / (1024.0 * 1024.0 * 1024.0)) << L" GiB\n";

        for (const glassdesk::DxgiOutputInfo& output : adapter.outputs) {
            if (output.suspectedXrealAir) {
                foundSuspectedXreal = true;
            }
            std::wcout << L"  Output " << output.deviceName
                       << (output.suspectedXrealAir ? L" [suspected XREAL Air]" : L"")
                       << (output.attachedToDesktop ? L" attached" : L" detached")
                       << L" rect=(" << output.desktopLeft << L"," << output.desktopTop << L")-("
                       << output.desktopRight << L"," << output.desktopBottom << L")\n";
            std::wcout << L"    monitor: " << nonEmpty(output.monitorString)
                       << L" id: " << nonEmpty(output.monitorDeviceId) << L"\n";
            std::wcout << L"    current: " << output.currentWidth << L"x" << output.currentHeight
                       << L" @ " << output.currentRefreshHz << L" Hz; refresh rates at this resolution:";
            for (const uint32_t rate : output.refreshRatesAtCurrentResolution) {
                std::wcout << L" " << rate;
            }
            if (output.refreshRatesAtCurrentResolution.empty()) {
                std::wcout << L" <none enumerated>";
            }
            std::wcout << L"\n";
        }
    }

    if (!foundSuspectedXreal) {
        std::wcout << L"No output was confidently identified as XREAL Air by monitor strings.\n";
        std::wcout << L"Use the monitor names above to confirm which adapter owns the glasses output.\n";
    }
}

struct RunningStat {
    uint64_t count = 0;
    double mean = 0.0;
    double m2 = 0.0;
    double minimum = std::numeric_limits<double>::max();
    double maximum = std::numeric_limits<double>::lowest();

    void add(double value) {
        ++count;
        const double delta = value - mean;
        mean += delta / static_cast<double>(count);
        m2 += delta * (value - mean);
        minimum = std::min(minimum, value);
        maximum = std::max(maximum, value);
    }

    double sampleStdDev() const {
        return count > 1 ? std::sqrt(m2 / static_cast<double>(count - 1)) : 0.0;
    }
};

class StreamingGuard {
public:
    explicit StreamingGuard(glassdesk::XrealImuChannel& imu) : imu_(imu) {}

    ~StreamingGuard() {
        stopQuietly();
    }

    void start() {
        const std::array<uint8_t, 1> startData{1};
        // Mark the stream as potentially active before the round trip. If the write
        // succeeds but the acknowledgement read fails, the destructor must still try
        // to send the documented stop command.
        active_ = true;
        imu_.runCommand(
            glassdesk::kImuCommandStreamControl,
            std::span<const uint8_t>(startData.data(), startData.size()));
    }

    bool stop() {
        if (!active_) {
            return true;
        }
        try {
            const std::array<uint8_t, 1> stopData{0};
            imu_.runCommand(
                glassdesk::kImuCommandStreamControl,
                std::span<const uint8_t>(stopData.data(), stopData.size()));
            active_ = false;
            return true;
        } catch (...) {
            return false;
        }
    }

private:
    void stopQuietly() noexcept {
        (void)stop();
    }

    glassdesk::XrealImuChannel& imu_;
    bool active_ = false;
};

bool containsText(const std::vector<uint8_t>& bytes, std::string_view needle) {
    const std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    return text.find(needle) != std::string_view::npos;
}

void streamImu(const glassdesk::XrealHidTopology& xreal, const Options& options) {
    std::wcout << L"\n== Explicit IMU streaming measurement ==\n";
    if (!xreal.imu) {
        std::wcout << L"Skipped: IMU interface not found.\n";
        return;
    }

    std::wcout << L"Explicit streaming mode enabled. This sends stop/start stream commands and then stops the stream.\n";
    glassdesk::XrealImuChannel imu(*xreal.imu);

    const std::array<uint8_t, 1> initialStop{0};
    const glassdesk::ImuCommandPacket stopAck = imu.runCommand(
        glassdesk::kImuCommandStreamControl,
        std::span<const uint8_t>(initialStop.data(), initialStop.size()));
    std::wcout << L"Initial stop acknowledgement bytes: " << asciiWide(hexBytes(stopAck.data)) << L"\n";

    if (options.readCalibration) {
        const std::vector<uint8_t> calibration = imu.readCalibrationBlob();
        std::wcout << L"Calibration blob bytes: " << calibration.size() << L"\n";
        std::wcout << L"Calibration contains IMU key: " << (containsText(calibration, "\"IMU\"") ? L"yes" : L"no")
                   << L", display key: " << (containsText(calibration, "\"display\"") ? L"yes" : L"no")
                   << L", display_distortion key: " << (containsText(calibration, "display_distortion") ? L"yes" : L"no") << L"\n";
    }

    StreamingGuard stream(imu);
    stream.start();
    std::wcout << L"IMU stream start acknowledged. Measuring for " << options.seconds << L" seconds...\n";

    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    const auto qpcNow = [] {
        LARGE_INTEGER value{};
        QueryPerformanceCounter(&value);
        return value.QuadPart;
    };

    const int64_t startedTick = qpcNow();
    const int64_t deadline = startedTick + static_cast<int64_t>(options.seconds) * frequency.QuadPart;
    int64_t firstSampleTick = 0;
    int64_t lastSampleTick = 0;
    int64_t previousSampleTick = 0;
    uint64_t previousDeviceTimestamp = 0;

    uint64_t sensorCount = 0;
    uint64_t otherPacketCount = 0;
    uint64_t timeoutCount = 0;
    uint64_t hostGapCount = 0;
    uint64_t timestampNonMonotonicCount = 0;
    uint64_t deviceTimestampGapCount = 0;
    RunningStat hostIntervalMs;
    RunningStat deviceTimestampDelta;
    RunningStat gyroAxis[3];
    RunningStat accelAxis[3];
    glassdesk::ImuSensorSample firstSample{};
    glassdesk::ImuSensorSample lastSample{};

    while (!g_stopRequested.load(std::memory_order_relaxed) && qpcNow() < deadline) {
        const std::span<const uint8_t> report = imu.readReport(250);
        if (report.empty()) {
            ++timeoutCount;
            continue;
        }

        glassdesk::ImuSensorSample sample;
        if (!glassdesk::parseImuSensorReport(report, sample)) {
            ++otherPacketCount;
            continue;
        }

        const int64_t sampleTick = qpcNow();
        ++sensorCount;
        if (sensorCount == 1) {
            firstSampleTick = sampleTick;
            firstSample = sample;
        } else {
            const double intervalMs =
                static_cast<double>(sampleTick - previousSampleTick) * 1000.0 /
                static_cast<double>(frequency.QuadPart);
            hostIntervalMs.add(intervalMs);
            if (intervalMs > 3.0) {
                ++hostGapCount;
            }
        }
        if (previousDeviceTimestamp != 0) {
            if (sample.timestampRaw >= previousDeviceTimestamp) {
                const uint64_t delta = sample.timestampRaw - previousDeviceTimestamp;
                deviceTimestampDelta.add(static_cast<double>(delta));
                // Hardware validation shows approximately 1,000,000 raw units per
                // millisecond. This is a diagnostic heuristic, not a wire-protocol assumption.
                if (delta > 2000000) {
                    ++deviceTimestampGapCount;
                }
            } else {
                ++timestampNonMonotonicCount;
            }
        }
        previousDeviceTimestamp = sample.timestampRaw;
        previousSampleTick = sampleTick;
        lastSampleTick = sampleTick;
        lastSample = sample;
        for (size_t axis = 0; axis < 3; ++axis) {
            gyroAxis[axis].add(sample.gyroScaled[axis]);
            accelAxis[axis].add(sample.accelScaled[axis]);
        }
    }

    const bool stopConfirmed = stream.stop();
    const int64_t endedTick = qpcNow();
    const double elapsedSeconds =
        static_cast<double>(endedTick - startedTick) / static_cast<double>(frequency.QuadPart);

    std::wcout << L"Streaming stop acknowledged: " << (stopConfirmed ? L"yes" : L"NO") << L"\n";
    if (g_stopRequested.load(std::memory_order_relaxed)) {
        std::wcout << L"Measurement interrupted by console control event.\n";
    }

    std::wcout << std::fixed << std::setprecision(3);
    std::wcout << L"Window: " << elapsedSeconds << L" s; sensor packets=" << sensorCount
               << L", other packets=" << otherPacketCount
               << L", read timeouts=" << timeoutCount << L"\n";

    if (sensorCount > 1) {
        const double sampleSpanSeconds =
            static_cast<double>(lastSampleTick - firstSampleTick) / static_cast<double>(frequency.QuadPart);
        const double hostRate = sampleSpanSeconds > 0 ?
            static_cast<double>(sensorCount - 1) / sampleSpanSeconds : 0.0;
        std::wcout << L"Host-observed sample rate: " << hostRate << L" Hz\n";
        std::wcout << L"Host inter-arrival ms mean/min/max/stddev: "
                   << hostIntervalMs.mean << L"/" << hostIntervalMs.minimum << L"/"
                   << hostIntervalMs.maximum << L"/" << hostIntervalMs.sampleStdDev()
                   << L"; gaps over 3 ms: " << hostGapCount << L"\n";
        std::wcout << L"Device timestamp delta raw mean/min/max: "
                   << deviceTimestampDelta.mean << L"/" << deviceTimestampDelta.minimum << L"/"
                   << deviceTimestampDelta.maximum
                   << L"; non-monotonic: " << timestampNonMonotonicCount
                   << L"; heuristic gaps over 2 ms: " << deviceTimestampGapCount << L"\n";
        std::wcout << L"Timestamp units are not assumed; reference drivers divide this raw value by 1000.\n";
    }

    if (sensorCount != 0) {
        std::wcout << L"First raw gyro: " << firstSample.gyroRaw[0] << L"," << firstSample.gyroRaw[1] << L"," << firstSample.gyroRaw[2]
                   << L" raw accel: " << firstSample.accelRaw[0] << L"," << firstSample.accelRaw[1] << L"," << firstSample.accelRaw[2] << L"\n";
        std::wcout << L"Scaled-channel variation before axis remapping/calibration (not a bias result if glasses moved):\n";
        for (size_t axis = 0; axis < 3; ++axis) {
            std::wcout << L"  gyro raw-axis " << axis << L" mean/stddev/min/max: "
                       << gyroAxis[axis].mean << L"/" << gyroAxis[axis].sampleStdDev() << L"/"
                       << gyroAxis[axis].minimum << L"/" << gyroAxis[axis].maximum << L"\n";
        }
        for (size_t axis = 0; axis < 3; ++axis) {
            std::wcout << L"  accel raw-axis " << axis << L" mean/stddev/min/max: "
                       << accelAxis[axis].mean << L"/" << accelAxis[axis].sampleStdDev() << L"/"
                       << accelAxis[axis].minimum << L"/" << accelAxis[axis].maximum << L"\n";
        }
    }
}

} // namespace

int wmain(int argc, wchar_t* argv[]) {
    Options options;
    if (!parseOptions(argc, argv, options)) {
        printUsage();
        return 2;
    }
    if (options.help) {
        printUsage();
        return 0;
    }

    SetConsoleCtrlHandler(consoleControlHandler, TRUE);
    std::wcout << L"GlassDesk hardware probe\n";
    std::wcout << L"Mode: passive enumeration";
    if (options.queryMcu) {
        std::wcout << L" + read-only MCU queries";
    }
    if (options.streamImu) {
        std::wcout << L" + explicit IMU streaming";
    }
    std::wcout << L"\n";

    try {
        const std::vector<HidDeviceInfo> hidDevices = glassdesk::enumerateHidDevices();
        const glassdesk::XrealHidTopology xreal = glassdesk::findXrealAir2Pro(hidDevices);
        printHidTopology(hidDevices, xreal, options.showIdentifiers);
        printDxgiTopology();

        if (options.queryMcu) {
            queryMcu(xreal, options.showIdentifiers);
        }
        if (options.streamImu) {
            streamImu(xreal, options);
        }
    } catch (const std::exception& error) {
        std::wcerr << L"\nProbe error: " << asciiWide(error.what()) << L"\n";
        return 1;
    }

    std::wcout << L"\nProbe complete.\n";
    return 0;
}
