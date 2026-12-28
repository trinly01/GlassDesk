---
name: glassdesk-architecture-review
description: Review GlassDesk changes against the low-latency architecture and performance budget
allowed-tools:
  - read
  - grep
  - glob
  - exec
---

Review the current diff or requested files against GlassDesk's performance architecture.

Check specifically for:
1. Final composition/presentation must occur on the GPU adapter that owns the XREAL output, not merely the largest-VRAM adapter.
2. Capture must not use GDI `BitBlt` for the production path. Prefer DXGI Desktop Duplication with dirty/move rects; use Windows Graphics Capture only as fallback or per-window source.
3. Render and capture threads must not block behind HID reads; IMU input must be late-latched.
4. No per-frame heap allocations, unbounded queues, busy polling, or cross-GPU copies without measurement.
5. Flip-model presentation, waitable swapchain/frame latency control, and present statistics must be preserved.
6. Monitor layout, virtual display lifetime, device removal, access-lost, occlusion, and hotplug paths must fail safely.
7. Text clarity must remain a first-class requirement: native panel resolution, correct scaling, dark background, and screen shrink presets.

Read `docs/performance.md` and `docs/architecture.md` before judging if they exist.
Report findings ordered by severity with file/line references.
