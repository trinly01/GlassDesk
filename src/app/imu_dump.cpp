// Diagnostic tool: streams fused orientation + calibrated IMU data to CSV for
// offline axis-mapping analysis. Guides the user through a timed rotation
// protocol with spoken instructions so motion segments align to known timestamps.

#include "tracking/imu_tracker.h"

#include <windows.h>

#include <sapi.h>

#include <chrono>
#include <cstdio>
#include <thread>

using namespace glassdesk;

struct Cue {
    int second;
    const char* instruction;
};

int main(int argc, char* argv[]) {
    const Cue cues[] = {
        {0,  "Sit still, look straight ahead"},
        {6,  "Turn right slowly"},
        {12, "Back to center"},
        {18, "Look down slowly"},
        {24, "Back to center"},
        {30, "Tilt head right"},
        {36, "Back to center"},
        {43, "Done"},
    };

    // "x" fails instead of overwriting an earlier recording.
    const char* path = argc > 1 ? argv[1] : "imudump.csv";
    FILE* out = nullptr;
    if (fopen_s(&out, path, "wx") != 0) {
        std::fprintf(stderr, "cannot create %s (does it already exist?)\n", path);
        return 1;
    }
    std::fprintf(out, "t_ms,qw,qx,qy,qz,gx,gy,gz,ax,ay,az\n");

    ImuTracker tracker;
    std::string error;
    if (!tracker.start(error)) {
        std::fprintf(stderr, "tracker start failed: %s\n", error.c_str());
        return 1;
    }

    std::printf("Cued logging for 45 seconds. Follow the spoken instructions.\n\n");

    CoInitialize(nullptr);
    ISpVoice* voice = nullptr;
    if (FAILED(CoCreateInstance(CLSID_SpVoice, nullptr, CLSCTX_ALL, IID_ISpVoice, (void**)&voice))) {
        voice = nullptr;
        std::printf("(speech unavailable, watch the printed cues instead)\n");
    }

    // Second argument: silent capture of N seconds, no cue protocol.
    const double silentSeconds = argc > 2 ? std::atof(argv[2]) : 0.0;
    const double duration = silentSeconds > 0.0 ? silentSeconds : 45.0;

    const auto start = std::chrono::steady_clock::now();
    size_t nextCue = 0;
    uint64_t lastDeviceNs = 0;
    while (true) {
        const auto now = std::chrono::steady_clock::now();
        const double elapsed = std::chrono::duration<double>(now - start).count();
        if (elapsed > duration) break;

        if (silentSeconds <= 0.0 && nextCue < sizeof(cues) / sizeof(cues[0]) && elapsed >= cues[nextCue].second) {
            std::printf("[%2ds] >>> %s\n", cues[nextCue].second, cues[nextCue].instruction);
            if (voice) {
                wchar_t wide[256];
                MultiByteToWideChar(CP_UTF8, 0, cues[nextCue].instruction, -1, wide, 256);
                voice->Speak(wide, SPF_ASYNC, nullptr);
            }
            ++nextCue;
        }

        OrientationSample s{};
        if (tracker.buffer().latest(s) && s.deviceNs != lastDeviceNs) {
            lastDeviceNs = s.deviceNs;
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - start).count();
            std::fprintf(out, "%lld,%.6f,%.6f,%.6f,%.6f,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f\n",
                (long long)ms,
                s.orientation.w, s.orientation.x, s.orientation.y, s.orientation.z,
                s.gyroRadPerSec.x, s.gyroRadPerSec.y, s.gyroRadPerSec.z,
                s.accelNorm.x, s.accelNorm.y, s.accelNorm.z);
        }
        std::this_thread::sleep_for(std::chrono::microseconds(300));
    }
    tracker.stop();
    std::fclose(out);
    if (voice) voice->Release();
    CoUninitialize();
    std::printf("logging complete\n");
    return 0;
}
