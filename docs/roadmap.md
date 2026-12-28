# GlassDesk roadmap

## Phase 0 - hardware and topology probe

Deliverables:

- Enumerate XREAL HID interfaces, including interface number, usage page/usage, path, and report metadata.
- Query read-only MCU state.
- Enumerate DXGI adapters/outputs, identify the GPU driving the glasses, and list the refresh modes actually exposed by the glasses output.
- Measure IMU stream rate, jitter, noise, axis scale/sign plausibility, and dropped reports only in an explicit streaming mode.
- Verify that IMU streaming is stopped on normal exit and console-close/Ctrl-C paths.
- Unit-test packet encoding/decoding and CRC32.

Exit criteria:

- Probe works on the user's Air 2 Pro.
- HID read/write behavior validated on Windows.
- Adapter/output ownership report matches reality.
- Available glasses refresh modes are recorded before committing the presentation harness to 120 Hz.
- Baseline behavior around display sleep/hotplug is documented enough to design the tracking fallback trigger.

## Phase 1 - presentation harness

Deliverables:

- Win32 borderless/fullscreen output window on the glasses display.
- D3D11 device created on the output-owning adapter.
- Waitable flip-model swapchain, frame latency 1.
- Test pattern rendered at native resolution and configurable refresh.
- Present/frame statistics logging.
- Minimal cross-adapter shared-texture/import experiment so NVIDIA-to-AMD viability is measured before the capture architecture depends on it.

Exit criteria:

- Stable 120 Hz test pattern.
- No cross-GPU present path.
- PresentMon baseline recorded.

## Phase 2 - tracking harness

Deliverables:

- Dedicated IMU thread.
- Calibration/blob retrieval or graceful fallback.
- Madgwick/Mahony gyro+accel fusion.
- Adaptive stationary gyro bias estimation.
- Recenter hotkey.
- Orientation ring buffer and late-latch API.
- Moving test scene in the presentation harness.

Exit criteria:

- Stable 3DoF head-tracked scene.
- No visible drift explosion over a normal work session.
- Measured motion-to-photon baseline.

## Phase 3 - single-screen desktop capture

Deliverables:

- DXGI Desktop Duplication capture of one monitor.
- Dirty/move rect accounting and cursor composition.
- Captured monitor rendered as one spatial panel.
- Access-loss and mode-change recovery.

Exit criteria:

- Readable desktop panel.
- Static desktop does not cause continuous unnecessary capture work.
- Capture survives resolution/monitor hotplug changes.

## Phase 4 - real multi-monitor workspace

Deliverables:

- `VirtualDisplayBackend` abstraction.
- VirtualDrivers VDD detection/integration.
- One to three AMD-pinned virtual monitors.
- Topology persistence/reassertion and crash cleanup.
- Multi-panel curved-wall layout.

Exit criteria:

- Windows sees real virtual monitors.
- Apps can be dragged onto them normally.
- Exiting GlassDesk does not strand the user in a broken topology.

## Phase 5 - optimization and fallback paths

Deliverables:

- Cross-GPU transfer measurement.
- WGC fallback/per-window capture evaluation.
- Optional independent-flip/tearing tuning.
- Power/thermal benchmark.
- Dirty rect end-to-end optimization.

Exit criteria:

- Measured performance budget met or documented exceptions understood.

## Phase 6 - product polish

Deliverables:

- Settings UI and tray controls.
- Layout presets.
- Edge-blur readability presets.
- Installer/update flow.
- Recovery instructions and first-run hardware checks.
- Signed release packaging.

## Explicit non-goals for the first release

- Firmware flashing or firmware modification.
- 6DoF positional tracking.
- SLAM/camera tracking.
- DRM-protected content capture.
- Linux/macOS support.
- Dense six-screen marketing layouts as the default experience.
