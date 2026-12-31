# GlassDesk

GlassDesk is a native Windows spatial multi-monitor workspace for tethered AR glasses, optimized for the XREAL Air 2 Pro on Windows 11. If you were waiting for **Nebula for Windows** — the beta that never shipped, in a product line XREAL no longer maintains — GlassDesk is the open-source alternative, except it renders the desktop you already have instead of a separate app launcher.

It turns your real desktop — physical monitors and up to three GPU-pinned virtual monitors — into a curved wall of large readable screens anchored in space, tracked at 120 Hz with ~5 ms pose-to-photon latency. The design goal is a smooth, power-efficient productivity workspace, not a demo scene.

![GlassDesk demo — rearranging displays in Windows Settings while the curved wall mirrors the topology live, captured from the glasses output](assets/glassdesk-demo.gif)

*Captured directly from the glasses output: displays are rearranged in Windows Settings and the curved wall reshuffles to mirror them live — perspective shifts are the user's head movement.*

## Download

Grab the latest `glassdesk.exe` from [Releases](https://github.com/trinly01/GlassDesk/releases) — a single self-contained file, no installer. Windows 10/11, XREAL Air 2 Pro verified; other XREAL models untested (reports welcome). The exe is not code-signed, so expect a one-time SmartScreen prompt.

## Status

Working product, daily-driveable on the target machine (ONEXPLAYER X1 Pro, AMD 890M + RTX 5060 Ti eGPU):

- **Plug-and-play**: the tray app runs in the background; the workspace appears in the glasses when you plug them in and parks cleanly when you unplug. Virtual monitors are session-scoped — they leave the desktop while the glasses are away (nothing invisible strands windows), and replugging restores the count, positions, and window layout.
- **Topology-faithful wall**: every attached output except the glasses themselves is captured and arranged to mirror the Windows display layout — primary monitor dead-center, others where they actually are, including vertical offsets.
- **Live everything**: rearrange displays in Settings, change resolutions, or adjust the virtual monitor count from the tray, and the wall reshuffles within a second.
- **Virtual monitors**: up to three, pinned to the iGPU, attached/detached live, owned-and-cleaned-up so you are never stranded with invisible windows.
- **Cross-GPU capture**: outputs on foreign adapters (the NVIDIA eGPU monitor) capture through a measured CPU transfer path; same-adapter capture is zero-copy.
- **Smooth cursor**: rendered as a scene sprite sampled at full render rate, not composited into capture frames.

## Usage

Run `glassdesk.exe`. There is no installer and the exe is fully self-contained: the virtual display driver package is embedded inside it and extracts on demand, the VC++ runtime is statically linked, and settings live in `%LOCALAPPDATA%\GlassDesk`. Copy the single file to any Windows 10/11 machine and it works; autostart is a per-user registry key toggled from the tray.

One-time setup per machine: right-click the tray icon → **Install / repair virtual display driver...** (elevated) — installs the signed VirtualDrivers VDD with the GlassDesk GPU-pinning configuration.

Tray menu:

- **Recenter view** (also Ctrl+Win+Home) — re-anchor the wall to where you are looking. Rarely needed: activation adopts your gaze automatically, and picking the glasses up after they rest for a while recenters on the settle.
- **Virtual monitors 0–3** — live attach/detach; persisted across restarts.
- **Wall size** — near/default/far presets for panel scale; fine-grained zoom is Ctrl+Win+PgUp/PgDn (or Plus/Minus) with instant feedback.
- **Start with Windows** — per-user autostart toggle.
- **Install / repair virtual display driver...** — elevated reinstall flow.
- **Quit** (also Ctrl+Win+Esc).

Topology arrangement, resolution, orientation and primary selection are edited in Windows Settings — the wall mirrors them live, deliberately.

## Getting readable text

The single most impactful adjustment is **Windows display scaling**, not any wall setting. The arithmetic is fixed by the hardware: at the default pixel-parity wall distance, 100%-scale text subtends only ~13 arcminutes — below the ISO 9241-303 minimum of 16. Set scaling to **125–150%** in Windows Settings → Display for each monitor you read from. Virtual monitors can always run 150%: nothing physical depends on them. Wall zoom then trades field coverage against magnification softness around that anchor. The reasoning and citations are in `docs/research-decisions.md` (D14).

The tray icon is the status indicator: dimmed while waiting for the glasses, full color when the workspace is live. Diagnostics: `%LOCALAPPDATA%\GlassDesk\glassdesk.log` is readable while running; `--console` attaches logs to the parent terminal instead.

Command-line flags: `--output`, `--capture`, `--no-capture`, `--virtual N`, `--no-tracking`, `--fov-deg`, `--predict-ms`, `--latch-margin-ms`, `--record`, `--console`, `--help`.

## Design priorities

1. Low motion-to-photon latency.
2. Text readability inside the Air 2 Pro's real 46-degree FOV.
3. Correct GPU selection on hybrid AMD+NVIDIA systems.
4. Low CPU/GPU/power use on handheld PCs.
5. Safe recovery of Windows monitor topology.
6. No firmware flashing, test-signed drivers, or telemetry.

## Architecture

- C++20 / Win32 / CMake / MSVC.
- D3D11 flip-model waitable-swapchain compositor on the adapter owning the glasses output.
- DXGI Desktop Duplication capture, one object per output on its owning adapter.
- Cursor as scene sprite: shape from duplication metadata, position sampled per render frame.
- Raw XREAL HID IMU stream at ~1 kHz with host-side fusion, late-latching, and short-horizon prediction.
- Signed VirtualDrivers VDD behind a backend abstraction, vendored in `third_party/vdd`.

See:

- `docs/architecture.md`
- `docs/performance.md`
- `docs/roadmap.md`
- `docs/research-decisions.md`
- `docs/hardware-bringup.md`
- `docs/hardware-validation.md`

## Building

`scripts\build-local.cmd` on a machine with Visual Studio 2022 Build Tools; the normal Visual Studio 17 2022 x64 CMake generator also works where VS is registered. CI builds with that generator.

## Hardware safety

GlassDesk does not flash firmware or silently change glasses settings. Head tracking requires the USB HID interface; video alone is not enough.

## License

MIT. See `LICENSE`.
