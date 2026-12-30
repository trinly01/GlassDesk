# Performance budget

The target is smooth productivity, not benchmark-only throughput. The Air 2 Pro can run at 120 Hz, so the worst-case frame interval is **8.33 ms**.

## Primary targets

| Metric | MVP target | Optimized target |
|---|---:|---:|
| Motion-to-photon latency | < 30 ms | < 20 ms |
| Dropped presented frames, active desktop | < 2% over 5 min | < 0.5% over 5 min |
| Compositor GPU time per frame on AMD 890M | < 2.5 ms | < 1.5 ms |
| Compositor CPU time per frame | < 1.5 ms | < 0.8 ms |
| IMU report rate | > 900 Hz sustained | ~1000 Hz sustained |
| IMU dropped/corrupt reports | < 1% | < 0.1% |
| Idle static desktop capture work (no cursor/content change) | near zero new frames | near zero new frames |
| Stationary yaw drift after bias settling | < 1 deg/min | < 0.3 deg/min |
| Memory working set, 3 monitors | < 350 MB | < 250 MB |
| Startup to first tracked frame | < 4 s | < 2 s |

## Hard rules

1. No GDI `BitBlt` production capture path.
2. No blocking HID read on the render thread.
3. No unbounded frame queues. Newest frame wins.
4. No busy polling when the desktop is idle.
5. No cross-GPU copy without a measurement and fallback policy.
6. No final presentation on a different adapter from the glasses output.
7. No per-frame heap allocations in capture/render hot paths.

## Measurement plan

### Measured so far (120 Hz mode, five-output wall, AMD 890M + RTX 5060 Ti)

| Metric | Measured | Method |
|---|---:|---|
| Pose latch-to-display latency | 4.6-7 ms | in-app pacer statistics, live session |
| Sustained frame rate during active use | 120 fps solid | in-app counters, head worn, desktop active |
| Wall composition | 5 captured outputs: laptop, NVIDIA primary, 3 AMD-pinned virtuals | live topology |
| NVIDIA-to-AMD cross-device transfer | ~1.2 ms per 1080p frame | CPU memcpy path, measured by probe |
| Cross-vendor shared textures | do not work (E_INVALIDARG) | measured in the Phase 1 experiment |
| Idle behavior | recomposition skipped entirely; capture arrivals stop on static desktop | in-app idle counters |
| Parked shell (no glasses) | ~0.1 CPU-seconds total over minutes | process accounting |
| Rendering with tray menu open | 120 fps uninterrupted | modal menu lives on the tray thread |
| IMU report rate | ~1000 Hz, zero timestamp gaps | in-app counters |
| Stationary yaw drift after bias settling | ~0.15 deg/min | offline replay of IMU recordings |

Earlier single-panel 60 Hz measurements are superseded; the numbers above are the current production configuration.

Known measurement caveat: unattended fps readings fluctuate (2-70 fps) because the idle-skip engages exactly as designed when the head is still and the desktop is static. Judging performance requires the glasses to be worn.

### Presentation

- Use `DXGI_FRAME_STATISTICS` in-app.
- Use Intel PresentMon externally to detect composed flip vs hardware/direct/independent flip.
- Compare `Present(1,0)` and optional tearing modes.
- Test at 60/90/120 Hz glasses modes.

### Capture

Measure per output:

- frame arrival timestamps and jitter;
- bytes or pixel area actually changed using dirty rects;
- CPU time in acquisition;
- GPU copy/transfer time;
- cross-GPU readback cost;
- behavior when content is static for 5 minutes.

### Tracking

Measure:

- HID report inter-arrival histogram;
- dropped device timestamps;
- gyro bias while stationary;
- orientation drift over 10 minutes;
- prediction error versus measured next orientation.

### Power

Because the target is a handheld PC, optimization includes battery use:

- compare dirty-rect-aware capture versus full-frame capture;
- compare 60 Hz versus 120 Hz output;
- measure idle GPU/CPU utilization;
- define idle as no cursor movement, no content change, and no window occlusion/mode change. Head movement is not idle because tracking requires continued composition;
- avoid recomposition when neither capture nor head pose changed, unless presentation timing requires it.

## Power and thermals (measured 2026-12-31)

The mobile scenario is the product's reason to exist, so the compositor's
marginal cost was measured on the production configuration (five-output
wall, 120 Hz, live content):

- Process CPU: ~2.4% of total system capacity sustained (~38% of one core on the test machine's 16 threads).
- GPU 3D engine (the AMD iGPU driving the glasses output): avg 13.4%, max 26% of one engine over a 20-second window with motion on screen.
- Idle with a static desktop and a still head: near zero by construction - the render loop skips recomposition entirely when neither capture nor pose changes.

Interpretation: at 13% of a single GPU engine the compositor is a minor
power contributor; the glasses' own microdisplays dominate the mobile
power budget regardless. WMI BatteryStatus discharge-rate reporting is
unpopulated on this platform (Modern Standby), so whole-system milliwatt
attribution was not measurable - the engine-utilization numbers above are
the actionable proxy.

Update (same day, later): dirty-rectangle capture shipped anyway, because
the benchmark measured aggregate GPU load while missing where the real
cost concentrates - the cross-adapter CPU memcpy path (~1.2 ms per 1080p
frame) that serves foreign-GPU outputs such as the primary monitor. The
implementation copies only the union of DXGI dirty rectangles and move
destinations: per-rect `CopySubresourceRegion` on the same-adapter path,
per-rect row memcpy under `D3D11_MAP_WRITE_NO_OVERWRITE` on the
cross-device path (the staging copy stays whole since it runs on the
foreign adapter where bandwidth is cheap). Fallbacks preserve correctness:
first frame, texture resize, rotated outputs, oversized rectangle lists,
and dirty area beyond half the frame all take the full-copy path. The
stats line reports `cp=partial/full` copy counts per activation.

## Text clarity budget

Performance is meaningless if text is unreadable. The governing metric is character visual angle: ISO 9241-303 sets 16 arcminutes as the minimum and 20-22 as the recommendation for sustained reading. The hardware ceiling is fixed - at 40.6 degrees horizontal the display resolves 1.27 arcminutes per pixel - so the budget arithmetic is exact:

- At the pixel-parity wall distance (~2.2 m for 1080p panels), Windows 100%-scale text lands at only ~13 arcminutes. Zooming the wall closer trades field coverage for size but cannot escape the tradeoff alone.
- **Windows display scaling on the captured outputs is the primary readability lever**: 150% scaling lifts parity-distance text to ~20 arcminutes, the recommended zone. This is the single most impactful user adjustment and costs only information density.
- Zooming past parity magnifies texels (soft but larger); zooming beyond it undersamples (scintillation). The default sits at parity because both directions are compromises.

Rendering rules that follow:

- Render final output at the glasses' native panel resolution.
- Preserve 1:1 source texture sampling where practical.
- Use high-quality filtering for curved meshes.
- Prefer slight screen shrink over placing text near blurred edges.
- Evaluate ClearType/grayscale text behavior carefully; do not assume normal desktop subpixel rendering survives compositing unchanged.
