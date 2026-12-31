# GlassDesk architecture

## Mission

GlassDesk is a native Windows spatial multi-monitor workspace for tethered AR glasses. The first optimization target is the XREAL Air 2 Pro connected to the ONEXPLAYER X1 Pro.

The product goal is not a flashy VR environment. It is a smooth, power-efficient, readable productivity monitor system.

## Core decisions

- Native Windows C++20.
- Direct3D 11 compositor (the backend abstraction stayed unnecessary; see below).
- DXGI Desktop Duplication first for monitor capture.
- Raw XREAL HID IMU input with host-side sensor fusion.
- External signed virtual display driver behind a backend abstraction.
- Final composition on the GPU adapter that owns the glasses output.

## High-level data flow

```text
Windows applications
    |
    v
physical/virtual monitors (virtuals pinned to the iGPU)
    |
    v
per-output DXGI Desktop Duplication objects
    |     same-adapter outputs: zero-copy into the compositor device
    |     foreign-adapter outputs: measured CPU transfer (~1.2 ms/1080p)
    v
persistent per-output textures (polled non-blocking on the render thread)
    |
    v
AMD-owned D3D11 compositor
    ^                            cursor: scene sprite, position sampled
    | late-latched orientation   per render frame, shape from duplication
    | + prediction               metadata - never composited into captures
    |
XREAL IMU worker thread -> orientation ring buffer (~1 kHz)
    |
    v
topology-faithful curved wall (positions mirror the Windows layout)
    |
    v
waitable flip-model swapchain on Air 2 Pro output
```

Concurrency reality, as built:

- **Render thread**: capture polling (non-blocking), scene rendering, presentation, hotkeys. Deliberately owns capture polling because acquisition is non-blocking and the frame budget benefits from exact ordering.
- **IMU thread**: device reads, fusion, ring-buffer publication.
- **Tray thread**: owns the tray icon and all menus. Mandatory because TrackPopupMenu is modal; shown from any render-adjacent thread it froze the glasses for the menu's lifetime.
- **Topology watcher thread** (per activation): polls a sub-millisecond win32 topology signature twice a second, debounces, and signals the render thread once per stable change.
- The **shell loop** owns activation: parked while the glasses are absent, running the compositor as one activation while present.

## Process structure

### Shell loop (main thread)

- Detects glasses presence with a cheap win32-only check.
- Parks at near-zero CPU while the glasses are absent; the tray stays fully alive.
- Runs the compositor as one activation while the glasses are present; unplugging unwinds cleanly (capture, window, watcher, all workspace virtuals) and replugging reactivates.
- Virtual monitors are session-scoped: on unplug the whole workspace set leaves the desktop (no invisible outputs stranding windows or the cursor), their desktop positions and every window's placement are snapshotted during unwind, and the next activation reattaches at the recorded positions and restores surviving windows. The tray toggle "Keep attached when unplugged" opts back into persistence for docked setups.
- Rapid repeated compositor failure gives up after three strikes; ordinary hotplug cycling is distinguished from failure.

### Render thread (inside an activation)

- Polls every duplication non-blocking, once per loop iteration.
- Late-latches the newest fused orientation immediately before drawing.
- Applies short-horizon prediction to estimated scanout time.
- Samples the cursor position fresh every frame with GetCursorPos and maps it onto the owning panel in desktop UV space.
- Skips recomposition entirely when nothing changed: no new capture frames, no cursor movement, no head motion.
- Handles topology-change signals: revalidates the glasses output (window follows moves, resize/loss reactivates), incrementally rebuilds capture (survivors keep their duplications and textures).

### Tray thread

- Owns the hidden tray window, the icon (dimmed waiting / lit connected), and the context menu.
- Modal menu blocking is harmless here; commands travel to the render loop as atomic flags, status changes travel back as posted messages.

### IMU thread

- Opens the XREAL HID interface, streams at ~1 kHz, timestamps with host QPC.
- Runs fusion and publishes orientation into a bounded ring buffer.
- Streaming is stopped on every exit path, console close included.
- Supervised: HID device loss (a USB reset during resume from sleep is the realistic trigger) kills the thread, and the render loop restarts it with capped exponential backoff rather than leaving tracking dead for the rest of the activation.

### Capture (per output, owned by the render thread)

- One DXGI Desktop Duplication per output, created on the adapter owning that output.
- Same-adapter outputs: frames are copied within the compositor device - zero-copy in practice.
- Foreign-adapter outputs (the RTX eGPU monitor): duplication runs on a small dedicated device on the owning adapter; frames cross through CPU memory once per change, measured at ~1.2 ms per 1080p frame. Cross-vendor shared textures were measured to fail, so no faster sanctioned path exists.
- Access loss and mode changes recreate the duplication internally; resolution changes need no orchestration.

## Lessons that shaped the build

- **Windows pins windows to coordinates, not outputs.** Rearranging displays does not fire WM_DISPLAYCHANGE and does not move application windows. The compositor window must revalidate and follow the glasses output on every topology change, or it ends up covering a physical monitor.
- **A fullscreen topmost window keeps showing its last frame as long as it exists.** Leaking the compositor window across activations stacked frozen zombie copies over physical monitors. Every activation resource is RAII-owned now.
- **The cursor does not belong in the capture texture.** Compositing it there costs a full-frame copy per mouse move and quantizes positions to frame delivery. A scene sprite with a per-frame sampled position is both cheaper and smoother.
- **Modal UI must never run on the render thread.** TrackPopupMenu blocks its caller's message loop; the tray owns menus on its own thread.

## Render-backend abstraction

Status note: this abstraction was planned but not built. The compositor is small enough that D3D11 types are used directly (SceneRenderer, DesktopDuplication, D3D11PresentTarget share them openly). The boundary below still describes the intended shape if a D3D12 cross-adapter transfer node ever becomes necessary; so far the measured CPU transfer path made it unnecessary.

Original plan:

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

- Panels are planar quads in world space, yawed to face the eye on the curved wall.
- The wall reproduces the actual Windows display topology: horizontal and vertical offsets map to world meters at a fixed density, the primary display anchors dead-center, and ordering matches the desktop so muscle memory transfers.
- Recentering adopts the full current orientation, roll included, so constant sensor-frame errors cancel out of the relative view: `q_display = inverse(q_recenter) * q_imu`. Gravity fusion keeps the horizon stable between recenters.
- Orientation is late-latched. Prediction is constant-velocity over the measured pipeline horizon; adding a scanout lead was measured to over-predict and make text swim.
- The rendered pose uses adaptive low-pass filtering (the SO(3) form of the 1 euro filter): heavy smoothing while still, nearly unfiltered during motion, with a smoothed cutoff transition so the regime change itself never causes steps.

## Capture policy

As validated on the target machine:

1. Same-adapter outputs (laptop panel, AMD-pinned virtual displays): duplication copies frames within the compositor device - effectively zero-copy.
2. The AMD pinning works exactly as hoped: virtual outputs enumerate as outputs of the AMD adapter itself.
3. Foreign-adapter outputs (the RTX eGPU monitor): duplication on a dedicated foreign device plus one CPU memcpy into the presentation device, measured at ~1.2 ms per 1080p frame - acceptable for a 60 Hz physical monitor and free when content is static. Cross-vendor GPU shared textures were measured and do not work (E_INVALIDARG).
4. Windows Graphics Capture remains the reserved fallback for outputs where duplication proves unstable or per-window capture is explicitly wanted. Not yet needed in practice.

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
