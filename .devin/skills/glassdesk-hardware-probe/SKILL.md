---
name: glassdesk-hardware-probe
description: Safely inspect XREAL HID/display state without changing firmware or device modes
allowed-tools:
  - read
  - grep
  - glob
  - exec
permissions:
  deny:
    - edit
---

Perform read-only XREAL hardware bring-up diagnostics.

Safety rules:
- Never flash firmware.
- Never send MCU commands that change display mode, brightness, electrochromic state, audio mode, or power state unless the user explicitly asks for that exact change in the current turn.
- Read-only enumeration and version/mode queries are allowed.

Check:
1. Windows sees USB VID `0x3318` / Air 2 Pro PID `0x0432` and HID interfaces 3 (IMU) and 4 (MCU).
2. Windows sees the Air 2 Pro display output and which GPU adapter owns it.
3. USB audio mode is active; if only video is present but HID is missing, suspect DisplayPort audio mode, cable orientation/contact issues, or a data-less cable.
4. Run the project probe binary only in read-only modes.

Report exact device paths, interface numbers, adapter names, and failure interpretations.
