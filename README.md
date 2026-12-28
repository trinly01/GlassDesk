# GlassDesk

GlassDesk is a native Windows spatial multi-monitor workspace for tethered AR glasses, initially optimized for the XREAL Air 2 Pro on Windows 11.

The project goal is a smooth, power-efficient, low-latency productivity workspace: a few large readable virtual monitors anchored in space, not a heavy demo scene.

## Status

Early prototype stage. The Phase 0 hardware/GPU-topology probe builds and has already validated XREAL HID enumeration, read-only MCU communication, adapter ownership, and Air 2 Pro refresh-mode exposure on the target machine. IMU streaming validation is the next hardware milestone.

## Design priorities

1. Low motion-to-photon latency.
2. Text readability inside the Air 2 Pro's real 46-degree FOV.
3. Correct GPU selection on hybrid AMD+NVIDIA systems.
4. Low CPU/GPU/power use on handheld PCs.
5. Safe recovery of Windows monitor topology.
6. No firmware flashing, test-signed drivers, or telemetry.

## Planned architecture

- C++20 / Win32 / CMake / MSVC.
- D3D11 flip-model waitable-swapchain compositor.
- DXGI Desktop Duplication capture with dirty/move rectangles.
- Raw XREAL HID IMU stream with host-side fusion and prediction.
- External signed virtual display driver behind an abstraction.

See:

- `docs/architecture.md`
- `docs/performance.md`
- `docs/roadmap.md`
- `docs/research-decisions.md`
- `docs/hardware-bringup.md`
- `docs/hardware-validation.md`

## Hardware safety

GlassDesk does not flash firmware or silently change glasses settings. Head tracking requires the USB HID interface; video alone is not enough.

## License

MIT. See `LICENSE`.
