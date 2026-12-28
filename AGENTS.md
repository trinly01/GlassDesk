# GlassDesk Agent Notes

## Toolchain

- Native Windows C++20 project.
- Visual Studio Build Tools 2022 is installed at `C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools`.
- Bundled CMake: `C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe`.
- Use `scripts\build-local.cmd` on this machine; the Visual Studio generator is acceptable only on machines where Visual Studio/Build Tools is registered with `vswhere`.

## Verification

From the repository root on the current machine, use:

```cmd
scripts\build-local.cmd
```

The local Build Tools installation is not registered with `vswhere`, so CMake's Visual Studio generator cannot discover it. The script uses `vcvars64.bat`, the bundled Ninja, and the bundled CMake. On machines with a registered Visual Studio installation, the normal Visual Studio 17 2022 x64 generator is also acceptable. CI uses that generator.

## Hardware safety

- Never flash firmware or modify XREAL firmware/update state.
- Do not send XREAL MCU commands that change display mode, brightness, electrochromic dimming, audio mode, or power state unless the user explicitly requests that exact change.
- Read-only enumeration and status queries are allowed.
- Head tracking requires the USB HID interfaces. If video works but VID `0x3318`/PID `0x0432` HID is absent, suspect cable/contact orientation, a data-less cable, or DisplayPort audio mode.

## Performance rules

- Do production capture with DXGI Desktop Duplication or Windows Graphics Capture, not GDI `BitBlt`.
- Choose the GPU adapter that owns the target display output; never choose merely by largest VRAM.
- Keep final presentation on the adapter driving the XREAL glasses whenever possible.
- Avoid cross-GPU copies unless measured and unavoidable.
- Keep the render loop free of blocking HID reads, unbounded queues, per-frame allocations, and busy polling.

## Git

- Keep commits small and explain why, not just what.
- Do not add generated-by or co-author trailers to commit messages.
