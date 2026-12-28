# Hardware validation log

## 2026-12-29 - initial probe, passive plus read-only MCU query

Machine: ONEXPLAYER X1 Pro, Windows 11 build 26300.

### USB/HID result

`glassdesk-probe --query-mcu` found four XREAL Air 2 Pro HID nodes for VID `0x3318` / PID `0x0432`:

- interface 3, input/output report length 65/65: selected as IMU candidate
- interface 4, input/output report length 65/65: selected as MCU candidate
- interface 5, input/output report length 65/65
- interface 6, input report length 3, consumer-control-like usage page `0x000c` / usage `0x0001`

The exact device paths are machine/session-specific and are printed locally by the probe.

### MCU protocol result

The Windows write path using a leading zero report-ID byte succeeded.

Read-only display-mode query returned status 0, value 1: mirror 60 Hz. The glass-ID query succeeded. Hardware identifiers are masked by default in probe output and are not recorded here.

This validates the MCU command serialization, CRC32, response parsing, and Windows HID report-ID rule on the target unit.

### DXGI result

Relevant topology:

- NVIDIA GeForce RTX 5060 Ti owns the separate 1920x1080 165 Hz external monitor.
- AMD Radeon 890M owns the internal display and the output identified as the Air 2 Pro.
- The Air 2 Pro output was identified by EDID vendor/product `MRG3135` at `\.\DISPLAY2` on this session.
- Current Air 2 Pro mode: 1920x1080 at 60 Hz.
- Enumerated refresh rates at 1920x1080: 60, 90, and 120 Hz.

Important consequence: 120 Hz is exposed through normal display modes on this machine. GlassDesk does not need to send a display-mode-changing MCU command merely to test 120 Hz presentation.

### Interpretation

- The final compositor should be created on the AMD adapter that owns the Air 2 Pro output, not on the RTX merely because it has more VRAM.
- Interface numbers 3 and 4 are correct on this unit, but the probe still logs usage/report metadata and paths because interface numbering must not be treated as proof in the general case.
- MCU read-only communication is now hardware-validated.

### Still pending

- Explicit user-approved IMU stream start/stop measurement.
- IMU rate, jitter, timestamp behavior, raw axis scale/sign, and stationary bias.
- Calibration-blob retrieval.
- DXGI Desktop Duplication viability on the glasses output and future virtual displays.
- Cross-adapter shared-texture experiment.

## 2026-12-29 - explicit IMU streaming and calibration test

User explicitly approved the state-changing streaming test. Command:

```text
glassdesk-probe --stream-imu --read-calibration --seconds 5
```

Results:

- Initial stream-stop command acknowledged.
- Factory calibration blob read successfully: 38,878 bytes.
- Calibration blob contains `IMU`, `display`, and `display_distortion` keys.
- Stream-start command acknowledged.
- Final stream-stop command acknowledged.
- Sensor packets in a 5.002 second window: 4,900.
- Other packets: 0.
- HID read timeouts during the streaming window: 0.
- Host-observed sample rate: 999.787 Hz.
- Host inter-arrival time: mean 1.000 ms, min 0.031 ms, max 2.081 ms, stddev 0.072 ms.
- Host inter-arrival gaps over 3 ms: 0.
- Device timestamps were monotonic for all samples.
- Raw device timestamp delta: mean about 1,000,002 units, consistent with a 1 kHz stream if the raw unit is nanoseconds.

Interpretation:

- The Air 2 Pro raw IMU stream works at essentially 1 kHz on this machine while video is connected.
- Windows HID access, report normalization, command serialization, CRC32, and stream start/stop safety are hardware-validated.
- The small minimum inter-arrival interval is expected USB/HID scheduling batching, not a true 32 kHz sample burst; jitter should be assessed with both host and device timestamps.
- Axis conversion, bias correctness, drift, and fusion behavior still require controlled rotation and stationary tests.

Calibration content is not committed because it is unit-specific and may contain hardware-identifying information.
