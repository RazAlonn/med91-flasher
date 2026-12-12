# MED9.1 Flasher (`med91-flasher`)

Cross-platform 64-bit desktop tool for Bosch MED9.1 ECUs over a **Tactrix OpenPort 2.0** cable.

Built in C++20 with **Qt 6.8** and a native OpenPort 2.0 driver (`third_party/openport2`) with no external J2534 DLL dependency. Windows releases are linked statically as a single 64-bit executable (`med91-flasher.exe`).

![MED9.1 Flasher](docs/screenshot.png)

## Features

- **Calibration-only flashing** (`0x1C0000..0x1F0000`, 192 KB) from a 2 MB MED9.1 binary, with automatic 132-descriptor checksum verification/correction, battery-voltage check, and progress/log view
- **Live Data** with a searchable picker, optional KWP2000 Fast Timing (`0x83`), and CSV logging
- **Fault Codes** for reading DTCs, viewing freeze frames, and clearing fault memory with automatic re-read
- **Automatic hot-plug detection** with cable selection when multiple cables are attached

## Download

Prebuilt binaries are available on the [Releases](https://github.com/RazAlonn/med91-flasher/releases) page. On Windows and Linux, keep the `data/` folder next to `med91-flasher`; on macOS, `data/` is bundled inside `med91-flasher.app`.

## Hardware & drivers

No J2534 DLL (`op20pt32.dll`) is required.

- **Windows 10/11 (x64):** Works with the existing `openport.sys` driver, `WinUSB` (`openport-winusb`), or Windows' inbox USB serial driver (`usbser.sys`). If Windows 11 blocks `openport.sys` with Code 39 (Memory Integrity), uninstall the legacy driver to use inbox USB serial or install `openport-winusb`.
- **macOS (Apple Silicon & Intel):** Plug and play over `/dev/cu.usbmodem*`; no driver install needed.
- **Linux (x64 & arm64):** Uses `/dev/ttyACM*`. Add your user to the `dialout` group (or add a udev rule for USB `0403:cc4d`) if permission is denied.

## Building from source

Clone with submodules:

```bash
git clone --recursive https://github.com/RazAlonn/med91-flasher.git
```

### Windows (x64)

Requires Visual Studio 2022 (C++ x64 tools), CMake 3.25+, Ninja, `clang-tidy`, and Python 3.

```powershell
# One-time static Qt 6.8.3 x64 (/MT) build (skipped if already present or MED9_QT_PREFIX is set)
powershell -ExecutionPolicy Bypass -File tools\build-qt.ps1

# Run unit & simulator tests under AddressSanitizer
powershell -ExecutionPolicy Bypass -File tools\build.ps1 asan

# Run clang-tidy checks
powershell -ExecutionPolicy Bypass -File tools\build.ps1 tidy

# Build standalone 64-bit release executable + staged data/
powershell -ExecutionPolicy Bypass -File tools\build.ps1 release
```

Release output is written to `build\release\med91-flasher.exe` alongside `build\release\data\`.

### macOS & Linux

Requires CMake 3.25+, Ninja, Qt 6.5+ (`brew install qt@6` on macOS, `qt6-base-dev` on Debian/Ubuntu), and `clang-tidy`.

```bash
# Run unit & simulator tests under ASan + UBSan
bash tools/build.sh asan

# Run clang-tidy checks
bash tools/build.sh tidy

# Build release application
bash tools/build.sh release
```
