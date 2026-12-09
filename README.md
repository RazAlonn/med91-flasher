# MED9.1 Flasher (`med91-flasher`)

Lightweight Windows desktop tool for Bosch MED9.1 ECUs over a **Tactrix OpenPort 2.0** (J2534) cable.

Built in C++20 with statically linked Qt 5.15.19 as a single 32-bit Windows executable (`med91-flasher.exe`) with no external runtime DLLs.

![MED9.1 Flasher](docs/screenshot.png)

## Features

- **Calibration-only flashing** (`0x1C0000..0x1F0000`, 192 KB) from a 2 MB MED9.1 binary, with automatic 132-descriptor checksum verification/correction, battery-voltage check, and progress/log view
- **Live Data** with a searchable picker, optional KWP2000 Fast Timing (`0x83`), and CSV logging
- **Fault Codes** for reading DTCs, viewing freeze frames, and clearing fault memory with automatic re-read

## Download

Prebuilt Windows binaries are available on the [Releases](https://github.com/RazAlonn/med91-flasher/releases) page. Extract the zip and keep the `data/` folder next to `med91-flasher.exe`.

## Requirements (building from source)

- Windows (32-bit x86 target; `op20pt32.dll` is x86-only)
- Visual Studio 2022 with C++ x86 build tools
- CMake 3.25+, Ninja (on `PATH` or in `toolchains\bin\`), `clang-tidy`, Python 3.13
- Static Qt 5.15.19 x86 (`/MT`), built once via `tools\build-qt.ps1` into `toolchains\qt-5.15.19-x86-static` (or pointed to via `MED9_QT_PREFIX`)

## Build & test

```powershell
# One-time static Qt 5.15.19 x86 build (skipped if already present)
powershell -ExecutionPolicy Bypass -File tools\build-qt.ps1

# Run unit & simulator tests under AddressSanitizer
powershell -ExecutionPolicy Bypass -File tools\build.ps1 asan

# Run clang-tidy checks
powershell -ExecutionPolicy Bypass -File tools\build.ps1 tidy

# Build standalone release executable + staged data/
powershell -ExecutionPolicy Bypass -File tools\build.ps1 release
```

The release output is placed in `build\release\med91-flasher.exe` alongside `build\release\data\`.

## Hardware note

Requires the Tactrix OpenPort 2.0 J2534 driver (`op20pt32.dll`) installed on Windows.
