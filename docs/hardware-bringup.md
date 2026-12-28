# Hardware bring-up notes

## Target device facts

- XREAL Air 2 Pro USB vendor ID: `0x3318`
- Air 2 Pro product ID: `0x0432`
- IMU HID interface: 3
- MCU HID interface: 4
- Air 2 Pro video also appears as a normal DisplayPort monitor.

## USB audio versus DisplayPort audio

Spatial applications need the USB HID interfaces. If video works but no `VID_3318` HID device exists:

1. Check cable orientation and connector seating.
2. Check whether the cable actually carries USB data as well as DisplayPort.
3. Check whether the glasses were switched into DisplayPort audio mode. DP-audio paths can close or disable the USB composite/HID path.
4. Test another full-featured USB-C cable or another host if available.

## Safe diagnostics

Allowed without special confirmation:

- Enumerate USB/HID devices, including usage page/usage/report-descriptor metadata where available. Do not assume interface numbers alone prove device function; use them as strong hints and log what was actually found.
- Query read-only display/MCU state.
- Enumerate DXGI adapters/outputs and the refresh modes exposed by the glasses output.
- Measure the IMU stream only when the user explicitly runs the probe's streaming mode. Starting or stopping the stream is a state-changing device command, so it is not part of passive diagnostics.
- When streaming is explicitly enabled, use RAII plus Ctrl-C/console-close handlers to send the documented stop command on every controlled exit path and log whether stop succeeded.

Never do these in GlassDesk development unless explicitly requested:

- Flash firmware.
- Write firmware update commands.
- Change display mode, brightness, electrochromic state, audio mode, or power state as a hidden side effect.

## Target machine topology

On the current ONEXPLAYER X1 Pro:

- AMD Radeon 890M drives the internal display and the Air 2 Pro.
- NVIDIA GeForce RTX 5060 Ti drives a separate external monitor.

This topology is ideal for exposing incorrect GPU-selection logic. GlassDesk must select adapters by output ownership, not memory size or performance preference alone.
