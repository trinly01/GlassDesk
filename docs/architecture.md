# GlassDesk architecture

## Mission

GlassDesk is a native Windows spatial multi-monitor workspace for tethered AR glasses. The first optimization target is the XREAL Air 2 Pro connected to the ONEXPLAYER X1 Pro.

The product goal is not a flashy VR environment. It is a smooth, power-efficient, readable productivity monitor system.

## Core decisions

- Native Windows C++20.
- Direct3D 11 compositor behind a render-backend abstraction.
- DXGI Desktop Duplication first for monitor capture.
- Raw XREAL HID IMU input with host-side sensor fusion.
- External signed virtual display driver behind a backend abstraction.
- Final composition on the GPU adapter that owns the glasses output.

## High-level data flow

```text
Windows applications
    |
    v
physical/virtual monitors
    |
    v
per-output capture workers
    |     DXGI Desktop Duplication first
    |     dirty/move rect aware
    v
capture frame store (newest-frame-wins, bounded)
    |
    v
cross-GPU transfer policy (only when source adapter differs)
    |
    v
AMD-owned D3D11 compositor
    ^
    | late-latched orientation + prediction
    |
XREAL IMU worker thread -> orientation ring buffer
    |
    v
curved spatial screen mesh composition
    |
    v
waitable flip-model swapchain on Air 2 Pro output
```

Control UI, hotkeys, settings, monitor topology, and virtual-display lifecycle are orchestrated by the app core but must not block the render loop.

## Process structure

### Main/UI thread

- Owns the control window/tray interface.
- Handles hotkeys and user settings.
- Receives display-change/device-change notifications.
- Starts/stops worker subsystems.
- Never performs per-frame capture or HID reads.

### IMU thread

- Opens XREAL HID interface 3.
- Starts/stops streaming using the documented command sequence.
- Reads reports at device rate (expected around 1 kHz).
- Timestamps each report with host `QueryPerformanceCounter` arrival time.
- Maintains device timestamp continuity, dropped-packet count, noise statistics, and clock-skew estimate.
- Runs sensor fusion and publishes orientation states into a bounded ring buffer.

### Capture workers

One logical worker per source output.

- Creates DXGI Desktop Duplication on the adapter owning that output.
- Uses short acquire/release windows.
- Handles `DXGI_ERROR_WAIT_TIMEOUT` as "no update".
- Recreates duplication on access loss/mode change.
- Extracts dirty/move metadata and cursor state.
- Publishes newest frame plus metadata; old frames are dropped rather than queued.

### Render thread

- Owns the final compositor device on the adapter driving the glasses.
- Waits on the frame-latency waitable object.
- Late-latches the newest fused orientation immediately before drawing.
- Applies short-horizon prediction to estimated scanout time.
- Draws curved screen meshes and cursor sprites.
- Presents at the target refresh rate and records frame statistics.

### Virtual display controller

- Talks to `VirtualDisplayBackend` implementations.
- Runs driver operations off the render thread.
- Reconciles desired topology against actual Windows monitors.
- Reasserts topology after hotplug/driver/application crashes.
- Cleans up GlassDesk-owned virtual monitors on exit where possible.

## Render-backend abstraction

The compositor must not expose D3D11 types outside the backend layer.

Conceptual interfaces:

```cpp
IRenderDevice
  - create on a specific DXGI adapter/LUID
  - create/import/shared textures
  - submit compositor draw batch

IPresentTarget
  - owns one waitable flip-model swapchain for one output
  - waitFrameLatency()
  - present(interval, allowTearing)
  - frameStatistics()

ITexture
  - opaque GPU image handle
  - size/format/owner-adapter metadata

ICaptureFrameSource
  - acquire newest frame or timeout
  - dirty/move metadata
  - cursor metadata
```

This boundary permits a later D3D12 cross-adapter transfer node without rewriting tracking, layout, capture orchestration, or application logic.

## Spatial rendering model

- Panels are planar or curved meshes in angular space.
- Default wall uses 1-3 large panels near center.
- Default content scale is user-adjustable, expected around 80-90% for edge blur avoidance.
- Recentering adopts the full current orientation, roll included, so constant sensor-frame errors (accelerometer bias, IMU-to-display misalignment) cancel out of the relative view: `q_display = inverse(q_recenter) * q_imu`. Gravity fusion keeps the horizon stable between recenters.
- Orientation is late-latched. Prediction is constant-velocity over the measured present horizon.
- Final orientation is not aggressively low-pass filtered; latency is worse than tiny jitter.

## Capture policy

Default policy per output:

1. If the output is owned by the same adapter as final composition, use Desktop Duplication directly.
2. If it is a GlassDesk virtual display pinned to AMD, use Desktop Duplication directly.
3. If it is owned by another adapter, measure transfer cost. Prefer pinning GlassDesk virtual displays to AMD to avoid this case.
4. Windows Graphics Capture fallback is reserved for outputs where duplication is unstable, cross-GPU readback is worse than DWM-mediated capture, or per-window capture is explicitly requested.

## GPU topology policy

- Identify outputs through DXGI adapter/output enumeration.
- Persist adapter LUIDs and display path identities where possible.
- Never choose a GPU merely because it has more VRAM.
- In the target machine, final composition belongs on AMD Radeon 890M when the Air 2 Pro is attached there.
- The RTX 5060 Ti may be useful for applications rendering onto virtual monitors, but final composition must avoid an unnecessary NVIDIA-to-AMD copy.

## Reliability requirements

- Handle `DXGI_ERROR_DEVICE_REMOVED`, `DXGI_ERROR_ACCESS_LOST`, occlusion, hotplug, sleep/resume, and driver restarts.
- Restore a safe 0DoF/static-wall mode if IMU disappears but video remains.
- Detect missing HID separately from missing video.
- Never leave the user without a path back to normal Windows display topology.
- Virtual display cleanup must be idempotent rather than dependent on perfect shutdown.

## Security/privacy constraints

- No firmware flashing.
- No hidden driver installation.
- No test-signed driver requirement.
- No telemetry in the core.
- Driver installation/update must be transparent and user-approved.
