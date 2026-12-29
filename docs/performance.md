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

### Measured so far (60 Hz mode, single center panel, AMD 890M)

| Metric | Measured | Method |
|---|---:|---|
| Pose latch-to-display latency | ~4.7 ms | `DXGI_FRAME_STATISTICS`, per-frame latch association |
| Sustained frame rate, all CPU cores busy | 60 fps, ~6 ms latency | render thread at `THREAD_PRIORITY_HIGHEST` |
| Idle CPU (still head, static desktop) | ~2% of one core | recomposition skipped entirely |
| Active CPU | ~6% of one core | |
| IMU report rate | ~1000 Hz, zero timestamp gaps | in-app counters |
| Stationary yaw drift after bias settling | ~0.15 deg/min | offline replay of IMU recordings |
| Working set | ~42 MB | |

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

## Text clarity budget

Performance is meaningless if text is unreadable.

- Render final output at the glasses' native panel resolution.
- Preserve 1:1 source texture sampling where practical.
- Use high-quality filtering for curved meshes.
- Prefer slight screen shrink over placing text near blurred edges.
- Evaluate ClearType/grayscale text behavior carefully; do not assume normal desktop subpixel rendering survives compositing unchanged.
