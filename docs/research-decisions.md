# Research decisions

Date: 2026-12-29

Evidence labels: **verified** means checked against a primary or near-primary source during project setup; **measured-report** means a credible hardware measurement exists but has not yet been reproduced here; **inference** means a reasoned engineering conclusion; **unverified** means still needs validation.

## D1. Native Windows C++20 first

**Decision:** Implement GlassDesk as native Windows C++20 with Win32, DXGI, Direct3D 11, CMake, and MSVC.

**Evidence:** Inference. The critical dependencies are Windows-specific low-level APIs: DXGI output ownership, Desktop Duplication, swapchain presentation, HID, monitor topology, and IddCx virtual displays.

**Rejected alternatives:** Electron/.NET for the compositor because they add runtime overhead and complicate exact GPU/presentation control; Rust is promising but would slow initial Win32/DXGI/WinRT integration.

**Confidence:** High.

**Next validation:** Build the probe and rendering harness on the ONEXPLAYER X1 Pro.

## D2. D3D11-first compositor

**Decision:** Use D3D11 for the first compositor, behind an interface that can later admit a D3D12 transfer/render backend.

**Evidence:** Verified Microsoft DXGI documentation: presentation latency is primarily controlled by flip-model swapchains, waitable frame latency objects, DWM/direct-flip behavior, and present timing rather than by choosing D3D12 over D3D11. D3D12 is useful later for explicit cross-adapter synchronization, but the initial compositor is simple textured-quad rendering.

**Rejected alternative:** D3D12-first because it adds complexity before measurement proves a need.

**Confidence:** High for MVP; medium for final architecture.

**Next validation:** Measure frame statistics and PresentMon behavior on the AMD-driven Air 2 Pro output.

References:
- https://learn.microsoft.com/windows/win32/direct3ddxgi/for-best-performance--use-dxgi-flip-model
- https://learn.microsoft.com/windows/win32/api/dxgi1_3/nf-dxgi1_3-idxgiswapchain2-setmaximumframelatency

## D3. Presentation path

**Decision:** Create the render device and swapchain on the DXGI adapter that owns the Air 2 Pro output. Use `DXGI_SWAP_EFFECT_FLIP_DISCARD`, `DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT`, and frame latency 1. Add optional tearing mode only where supported. Measure whether independent flip engages.

**Evidence:** Verified Microsoft flip-model documentation. Adapter-output matching is required to avoid cross-GPU copies; inference strongly supported by DXGI adapter/output ownership.

**Rejected alternative:** Selecting the GPU with the largest VRAM. On the target machine that chooses the NVIDIA GPU even though the glasses are driven by AMD.

**Confidence:** High.

**Next validation:** Prototype a 120 Hz test-pattern present loop and inspect PresentMon hardware/direct-flip mode.

## D4. Capture path

**Decision:** Use DXGI Desktop Duplication as the default monitor-capture backend, one duplication object per output on the output-owning adapter. Use dirty/move rectangles. Architect a capture abstraction so Windows Graphics Capture can be added as a measured fallback or per-window source.

**Evidence:** Verified Microsoft Desktop Duplication documentation: it returns desktop images as DXGI surfaces and exposes dirty/move rectangles. The Win32CaptureSample maintainer notes WGC has advantages for per-window capture and multi-adapter mediation but lacks dirty-region reporting. For mostly static productivity content, dirty rects are expected to reduce GPU and power work substantially.

**Rejected alternatives:** GDI `BitBlt` production capture because it forces CPU copies and scales poorly; WGC-only because it lacks dirty-region reporting and adds WinRT/DispatcherQueue complexity.

**Confidence:** Medium-high.

**Next validation:** On the target machine, compare DD and WGC frame pacing, GPU cost, cross-GPU behavior, and idle power for the same monitor topology.

References:
- https://learn.microsoft.com/windows/win32/direct3ddxgi/desktop-dup-api
- https://github.com/robmikh/Win32CaptureSample/issues/48
- https://github.com/robmikh/Win32CaptureSample/issues/24

## D5. Raw IMU fusion first

**Decision:** Read the Air 2 Pro's raw IMU stream directly and implement host-side fusion. Start with Madgwick or Mahony using gyro+accelerometer. Treat magnetometer yaw assist as optional later.

**Evidence:** Verified ar-drivers-rs reads raw gyro/accelerometer reports and applies calibration/bias. Halone reports Air 2 Pro raw IMU support at roughly 994 Hz; another measured report saw roughly 1067 Hz. Exact behavior on this unit must be measured.

**Rejected alternatives:** Relying on AirAPI as a black box because it is older, harder to optimize, and less transparent; relying on magnetometer first because magnetic disturbances near eyewear electronics are expected.

**Confidence:** High for raw-fusion-first; medium for exact filter tuning.

**Next validation:** `glassdesk-probe --imu` must measure report rate, gaps, axis scale, noise, and bias on the user's Air 2 Pro.

References:
- https://halone.dev/hardware/xreal-hid
- https://halone.dev/hardware/
- https://github.com/badicsalex/ar-drivers-rs

## D6. XREAL HID implementation details

**Decision:** Implement the XREAL protocol directly over HIDAPI. On Windows, prepend report ID `0x00` to writes. Use IMU interface 3 and MCU interface 4 for Air 2 Pro. Use the documented stop/calibration/start sequence.

**Evidence:** Verified: ar-drivers-rs PR #26 fixed Windows HID writes by adding the leading report ID byte. Halone documents interface numbers, packet heads, CRC32, command sequence, and reply status byte behavior.

**Rejected alternative:** Directly copying AirAPI behavior without validating Windows-specific HID details.

**Confidence:** High.

**Next validation:** Probe must read glass ID/display mode and receive IMU samples on the user's device.

References:
- https://github.com/badicsalex/ar-drivers-rs/pull/26
- https://halone.dev/hardware/xreal-hid

## D7. Virtual display strategy

**Decision:** Implement a `VirtualDisplayBackend` abstraction. Primary backend: external signed VirtualDrivers Virtual-Display-Driver. Do not embed or fork a driver initially. Validate count reconciliation, GPU pinning, and orphan cleanup before committing to multi-monitor UX.

**Evidence:** Verified: VirtualDrivers Virtual-Display-Driver is MIT licensed, publishes signed x64/ARM64 driver packages, supports Windows 10/11, dynamic display count/configuration, and GPU selection. Its named-pipe interface is coarse and count-based, so local reconciliation and topology reassertion are required.

**Rejected alternatives:** Parsec VDD as a dependency because it is closed-source/licensed for Parsec use; test-signed drivers because requiring test mode is unacceptable; writing/signing a custom IddCx driver first because signing cost and maintenance are premature.

**Confidence:** Medium-high.

**Next validation:** Install/evaluate VDD explicitly, then test 1–3 monitor creation, crash cleanup, GPU adapter selection, and capture behavior on build 26300.

References:
- https://github.com/VirtualDrivers/Virtual-Display-Driver
- https://github.com/VirtualDrivers/Virtual-Display-Driver/releases/tag/24.12.24

## D8. Product UX constraint

**Decision:** Optimize for a few large readable panels, not many small windows. Use dark backgrounds, curved-wall placement, and screen shrink presets around 80–90%.

**Evidence:** Verified hardware constraint/inference: Air 2 Pro has a 46-degree FOV and edge blur; user experience reports consistently emphasize text readability limits.

**Rejected alternative:** Marketing-style six-monitor dense layouts as the default.

**Confidence:** High.

**Next validation:** Real-use text readability test at multiple scale/distance/curvature settings.

## D9. Red-team corrections before Phase 0

**Decision:** Proceed with Phase 0 after tightening the probe safety and measurement contract.

**Red-team corrections adopted:**

1. Starting/stopping IMU streaming is a state-changing command and must require an explicit streaming mode rather than happening during passive enumeration.
2. HID interface numbers are strong hints, not proof; the probe must log interface number, usage page/usage, device path, and report metadata before selecting IMU/MCU endpoints.
3. The probe must enumerate the actual refresh modes exposed by the Air 2 Pro output before Phase 1 commits to 120 Hz.
4. Cross-adapter sharing must be measured in Phase 1 instead of being deferred to Phase 5.
5. Stationary yaw drift must have a measurable target: under 1 degree per minute after bias settling for MVP, under 0.3 degree per minute optimized.
6. "Idle capture" means no cursor movement, no content change, and no occlusion/mode change; head movement still requires rendering.

**Verdict:** GO for implementing Phase 0. The corrections change probe requirements, not the overall architecture.

**Confidence:** High.

## D10. Phase 0 hardware validation outcome

**Decision:** Proceed to the presentation harness using the validated hardware assumptions.

**Measured on the target machine:**

- XREAL Air 2 Pro HID interfaces 3 and 4 are present and openable.
- Windows HID writes work with the leading zero report-ID byte.
- Read-only MCU display-mode and glass-ID queries succeed.
- Air 2 Pro output is identified by EDID `MRG3135` on the AMD Radeon 890M adapter.
- The output exposes 1920x1080 at 60/90/120 Hz through normal display modes.
- IMU streaming reaches 999.787 host-observed Hz with zero gaps over 3 ms during the 5-second test.
- Factory calibration retrieval succeeds and includes IMU/display/distortion sections.

**Implication:** The riskiest protocol and GPU-topology assumptions are no longer theoretical. The next risk is presentation behavior: direct-flip/independent-flip, waitable swapchain pacing, and cross-adapter sharing.

**Confidence:** High for this machine and firmware; medium for other Air 2 Pro units.

## D11. Cursor as scene sprite, never in the capture texture

**Decision:** The mouse cursor is drawn as a scene-level sprite. Shape extraction (with inversion-layer decode) stays in the duplication because that decode is intricate and shapes change rarely; the position is sampled fresh with GetCursorPos every render frame and mapped onto the owning panel in desktop UV space.

**Evidence:** Measured behavior of the original design: compositing the cursor into the captured texture cost a full-frame GPU copy plus compositing draws per mouse move per output, and positions were quantized to duplication frame delivery - the user-visible lag and skipping in the glasses. Mouse movement is the most frequent visual change in normal productivity use, making this the worst possible place to spend bandwidth.

**Consequences:** Movement costs essentially nothing and updates at the full 120 Hz render rate; pointer-only duplication frames no longer count as captures; the scanout-space rotation dance disappeared because panel geometry is desktop-oriented. The idle-skip must treat cursor movement as a visual change or the sprite freezes on a static desktop.

**Confidence:** High, validated in use.

## D12. Tray on a dedicated UI thread

**Decision:** The tray icon, its hidden window, and all menus live on a dedicated UI thread with a real GetMessage loop. Commands travel to the render loop as atomic flags; status changes travel back as posted messages.

**Evidence:** Measured: TrackPopupMenu is modal and hijacks its calling thread. Shown synchronously from the render loop it froze capture, rendering, and presentation for the menu's lifetime - the glasses went still exactly when the user opened the menu. After the move, sustained 120 fps rendering was measured with the menu open.

**Confidence:** High, validated in use.

## D13. Windows window placement versus display topology

**Decision:** The compositor revalidates the glasses output on every topology change: a moved rectangle repositions the window, resized or vanished glasses reactivate cleanly. All activation resources are RAII-owned.

**Evidence:** Two measured failure modes. Windows pins windows to coordinates rather than outputs, so rearranging displays in Settings strands the fullscreen compositor window at stale coordinates over physical monitors - and pure rearrangement does not even fire WM_DISPLAYCHANGE. And a fullscreen topmost window keeps displaying its last presented frame for as long as it exists, so leaking it across activations stacked frozen zombie copies over whatever occupied the stale coordinates.

**Confidence:** High, validated in use.

## D14. Spatial comfort parameters: what the evidence supports

**Decision:** Keep the eye-distance parameter as the single zoom control, with the default at pixel parity (~2.2 m for 1080p panels), presets at 1.6/2.2/3.2 m, and document Windows display scaling as the primary readability lever. No independent curvature control. Angular compression of wide walls is not implemented and stays a measured-future-item, not a documented feature.

**Evidence, gathered 2026-12-30 from standards, literature, and product practice:**

1. **Character visual angle is the readability metric that matters.** ISO 9241-303: minimum 16 arcminutes for occasional reading, 20-22 recommended for regular work. A Berkeley/HFES study measured productivity improving up to 30% at ~23 arcmin versus 14-16 arcmin. MIL-STD-1472F lineage: 16 arcmin critical minimum, 10 for non-critical only.
2. **The glasses are the hard ceiling**: 46 deg diagonal FOV on a 16:9 panel means ~40.6 deg horizontal, so 47.3 px/deg = 1.27 arcmin per display pixel. No rendering trick exceeds that angular pixel density.
3. **Pixel parity is the natural default.** Immersed's own guidance: aim for 1:1 mapping between virtual screen pixels and headset pixels. At 2.2 m a 1080p GlassDesk panel samples at 1.21 arcmin/px - parity x0.96, essentially exact. Zooming past parity buys text size with magnification blur; zooming beyond it undersamples and text scintillates.
4. **The uncomfortable arithmetic**: Windows 100%-scale text (~11 px cap height) is only ~13 arcmin at the parity distance - below the ISO minimum. At the near preset (1.6 m, parity x1.27) it reaches ~18 arcmin but the panel spills past the horizontal FOV. **Wall zoom alone cannot produce both comfortable text and full-panel visibility; Windows display scaling on the captured outputs is the lever that does.** At 150% scaling, parity-distance text reaches ~20 arcmin - the recommended zone - at the cost of information density, which is the user's explicit tradeoff to make.
5. **Distance is not a comfort/vergence dimension here.** In mirrored mode both eyes receive identical images, so vergence rests at the fixed optical focal plane regardless of the rendered distance parameter. Immersed's "prefer large and far for less eye strain" applies to stereo VR vergence and does not transfer. For GlassDesk the parameter is purely angular size, and labeling it wall size rather than distance is honest.
6. **Curvature needs no independent control**: the cylindrical wall keeps outer panel surfaces facing the eye, which is geometrically correct at any radius, matching the flat-or-curved practice of established products.
7. XREAL's own Nebula arranges roughly 27-inch virtual monitors at user-adjustable distances; users in reviews describe productivity text as readable but comfort-limited, consistent with the arcmin arithmetic above.

**Confidence:** High on the arithmetic and standards; medium on individual comfort variance, which the presets exist to absorb.

References:
- ISO 9241-303 character height requirements (16 arcmin minimum, 20-22 recommended)
- Ko, Mohapatra, Bailey, Sheedy, Rempel - Font Size and Reflective Glare, HFES 2012
- MIL-STD-1472F display legibility guidance via FAA HFDS chapter 5
- https://docs.immersed.com/faq/tips-to-improving-screen-clarity/

## D15. What the evidence rejected: angular compression and EDID scaling leverage

**Decision:** Do not implement angular compression of wide walls, and do not pursue EDID physical-size tuning through the current virtual display driver.

**Evidence, gathered 2026-12-30:**

1. **Compression is geometrically self-defeating for a readability-first product.** Angular position and angular size are locked together: compressing the positions of far panels without overlap requires shrinking their angular size proportionally - which degrades text on exactly the panels the user turns toward in order to read. Splitting the difference (moderate position compression plus moderate shrink) is fisheye-interface thinking applied to a medium where the user can simply rotate their head. No surveyed product compresses: XREAL Nebula uses fixed sparse placement, Immersed uses free user placement, and physical multi-monitor battlestations are the literal reference experience. Panels at 60-80 degrees are reached by head rotation, within the comfortable occasional range, and the wall's spatial faithfulness - the product's core identity - stays exact. The earlier architecture-doc claim that compression existed was documentation ahead of implementation and has been removed.
2. **EDID physical-size tuning is not available.** The idea: declare virtual monitors as small physical panels (laptop-class ~13 inches at 1080p) so Windows treats them as high-DPI and offers or applies 150% scaling by default. The vdd_settings.xml schema contains monitor_emulation/physical_width_mm/physical_height_mm keys, but the file's own analysis notes they are loaded and never used - the driver hardcodes EDID dimensions. Leverage would require a driver fork, which is disproportionate for a setting the user can apply once in Windows Settings. Recorded here so the idea is not re-researched.
3. **The far zoom preset was corrected from 3.2 m to 2.8 m.** At 3.2 m, 100%-scale text subtends ~9 arcminutes - below even the 10-arcminute non-critical floor - making the preset an attractive nuisance for productivity. 2.8 m keeps the overview value while sitting at the edge of usefulness.
4. **Readability guidance is delivered at first activation** as a one-shot tray notification, because that is the only moment the advice is actionable: scaling must be set in Windows Settings per display, and the first activation is when the user first has something to read.

**Confidence:** High on the compression geometry - it is arithmetic, not taste. Medium on the preset boundary, which individual preference may legitimately override; the hotkey zoom range still permits 4.5 m for users who want it.
