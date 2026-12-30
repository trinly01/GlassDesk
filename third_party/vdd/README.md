# Virtual Display Driver (vendored)

Source: https://github.com/VirtualDrivers/Virtual-Display-Driver
Release: 26.12.3 (2026-12-03), `VirtualDisplayDriver-x64.Driver.Only.zip`
License: MIT / CC0 (see upstream repository)

Files in `driver/` are the unmodified signed driver package.
`vdd_settings.xml` is the GlassDesk-specific configuration:

- 3 virtual monitors
- render GPU pinned to `AMD Radeon(TM) 890M Graphics` so virtual-monitor
  frames live in the same memory domain as the XREAL glasses' presentation
  device (avoids NVIDIA-to-AMD cross-GPU copies)
- 1920x1080 with 60/90/120 Hz modes

Install (elevated, from repo root):

    powershell -ExecutionPolicy Bypass -File scripts\install-vdd.ps1
