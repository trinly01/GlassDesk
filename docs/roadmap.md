# GlassDesk roadmap

Status legend: **done** means validated on the target machine; **partial** means the core exists with known gaps.

## Phase 0 - hardware and topology probe — done

Validated on the target Air 2 Pro: HID enumeration, read-only MCU queries, adapter/output ownership, 60/90/120 Hz mode exposure, ~1 kHz IMU streaming with zero gaps, factory calibration retrieval. See `docs/hardware-validation.md`.

## Phase 1 - presentation harness — done

- Win32 borderless output window on the glasses display.
- D3D11 device created on the output-owning adapter (AMD 890M).
- Waitable flip-model swapchain, frame latency 1.
- 120 Hz presentation with measured ~4.7 ms pose-to-photon latency.
- Cross-adapter experiment run: cross-vendor shared textures measured to fail (E_INVALIDARG), which shaped the capture architecture.

## Phase 2 - tracking harness — done

- Dedicated IMU thread, ~1000 Hz sustained.
- Madgwick-style gyro+accel fusion with adaptive stationary bias estimation.
- Recenter hotkey (Ctrl+Win+Home) that absorbs constant sensor-frame error.
- Orientation ring buffer, late-latch at frame-slot time, short-horizon prediction.
- Adaptive low-pass pose filter (1€-style on SO(3)): heavy smoothing while still, nearly unfiltered in motion.

## Phase 3 - desktop capture — done

- DXGI Desktop Duplication per output on the output-owning adapter.
- Access-loss and mode-change recovery.
- Static desktops cost no capture work; frames arrive only on change.
- Cursor decoupled from capture entirely: shape from duplication metadata, position sampled per render frame, drawn as a scene sprite. (The original in-texture compositing was built, measured to cost a full-frame copy per mouse move, and replaced.)

## Phase 4 - real multi-monitor workspace — done

- `VirtualDisplayBackend`: detection, attach/detach, ownership markers, orphan cleanup after crashes.
- VirtualDrivers VDD 26.12.3 vendored, installed by `scripts/install-vdd.ps1` (or the tray menu), configured AMD-pinned: virtual outputs enumerate on the AMD adapter itself, so capture is zero-copy.
- Foreign-adapter outputs (the NVIDIA eGPU monitor) capture through a measured CPU transfer path (~1.2 ms per 1080p frame).
- Topology-faithful curved wall: panel positions reproduce the actual Windows display arrangement, primary anchored dead-center.
- Hot reload: a background watcher detects every topology change kind (rearrangement, resolution, hotplug, primary reassignment) with a debounced sub-millisecond signature poll; survivors keep their capture objects.
- The compositor window follows the glasses when the layout rearranges.

## Phase 5 - optimization and fallback paths — partial

Done:

- Cross-GPU transfer measured; cross-vendor zero-copy proven impossible, CPU path measured and in production.
- Idle behavior: no recomposition when nothing changes; static desktop plus still head costs near zero.
- Power/thermal benchmark on the production configuration: ~2.4% system CPU and ~13% of one GPU 3D engine sustained at 120 Hz with live content (docs/performance.md).
- Dirty-rect capture: copies now cover only the union of DXGI dirty rectangles and move destinations - per-rect subresource copies same-adapter, per-rect row memcpy on the cross-device CPU path where the ~1.2 ms full-frame cost actually lived. Full-copy fallback covers first frames, resizes, rotated outputs, and large dirty areas.

Pending:

- WGC fallback/per-window capture evaluation.
- Independent-flip/tearing tuning.

## Phase 6 - product polish — partial

Done:

- Tray application: status icon (dimmed waiting / lit connected), recenter, live virtual monitor count, autostart toggle, driver install/repair, quit.
- Tray on its own UI thread: menus never freeze rendering.
- Settings persistence, single-instance enforcement, WINDOWS subsystem with `--console` dev mode and live-readable log file.
- Plug-and-play lifecycle: the shell parks when the glasses are absent and activates on plug-in; unplugging migrates virtual-monitor windows back to visible displays.
- Portable distribution model: no installer, exe plus embedded-config driver payload.

Done (continued):

- First-run guidance: a one-shot tray notification points at the driver install when it is missing.
- Auto-recenter: activation adopts the current gaze, and picking the glasses up after a rest recenters on the settle - the manual hotkey is a refinement, not a requirement.
- Wall comfort zoom: Ctrl+Win+PgUp/PgDn hotkeys and tray presets, persisted. A settings dialog was deliberately rejected: Windows Settings owns topology natively, the tray owns operations, and spatial comfort tuning needs live feedback, not a dialog.

Pending:

Done (continued):

- Resume-from-sleep audit and IMU tracker supervision: the tracker thread died permanently on HID device loss (USB reset on resume being the realistic trigger), leaving the wall gaze-locked off until replug. The render loop now supervises it with capped exponential backoff, and a failed initial start retries too. GPU device loss already self-healed through the exception path; duplication loss through its own re-acquire backoff; glasses output loss through the park/activate lifecycle.

- Layout presets beyond wall distance (focus mode: center-only large).
- Edge-blur readability presets.
- First-run hardware checks and recovery instructions.
- Signed release packaging.

## Explicit non-goals for the first release

- Firmware flashing or firmware modification.
- 6DoF positional tracking.
- SLAM/camera tracking.
- DRM-protected content capture.
- Linux/macOS support.
- Dense six-screen marketing layouts as the default experience.
