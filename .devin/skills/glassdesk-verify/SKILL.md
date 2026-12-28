---
name: glassdesk-verify
description: Configure, build, and test GlassDesk with the local MSVC/CMake toolchain
allowed-tools:
  - read
  - grep
  - glob
  - exec
---

Verify GlassDesk on this Windows machine.

Use the Visual Studio Build Tools CMake bundled at:
`C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe`

Preferred verification sequence from the repository root:

```powershell
$cmake = 'C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
& $cmake -S . -B build -G "Visual Studio 17 2022" -A x64
& $cmake --build build --config Release
& $cmake --build build --config Debug
ctest --test-dir build -C Release --output-on-failure
```

If `ctest` is not on PATH, use the `ctest.exe` beside that `cmake.exe`.

Rules:
- Treat build warnings as important; do not hide them.
- Do not install system-wide build tools without asking.
- Do not run firmware update tools or write XREAL display/MCU modes during verification.
- If hardware is connected, you may additionally run `glassdesk-probe` read-only checks.
