# MED9.1 Flasher (`med91-flasher`)

Cross-platform 64-bit desktop tool for Bosch MED9.1 ECUs over a **Tactrix OpenPort 2.0** cable or a **MeatPi WiCAN Pro** (USB or wireless).

Built in C++20 with **Qt 6.8** and a native OpenPort 2.0 driver (`third_party/openport2`) with no external J2534 DLL dependency. Windows releases are linked statically as a single 64-bit executable (`med91-flasher.exe`). A WiCAN Pro is driven over its own J2534 PassThru server on TCP — no driver, no DLL; see [docs/WICAN.md](docs/WICAN.md).

![MED9.1 Flasher](docs/screenshot.png)

## Features

- **Calibration-only flashing** (`0x1C0000..0x1F0000`, 192 KB) from a 2 MB MED9.1 binary, with automatic 132-descriptor checksum verification/correction, battery-voltage check, and progress/log view
- **Live Data** with a searchable picker, optional KWP2000 Fast Timing (`0x83`), and CSV logging
- **Fault Codes** for reading DTCs, viewing freeze frames, and clearing fault memory with automatic re-read
- **Automatic hot-plug detection** with cable selection when multiple cables are attached
- **WiCAN Pro transport** (USB network mode, the WiCAN's own WiFi hotspot, or a LAN address): talks to the WiCAN's J2534 server over TCP — no J2534 DLL, no driver install

## Download

Prebuilt binaries are available on the [Releases](https://github.com/RazAlonn/med91-flasher/releases) page. On Windows, keep the `data/` folder (and optional `drivers/` folder if included) next to `med91-flasher.exe`; on Linux, keep `data/` next to `med91-flasher`; on macOS, `data/` is bundled inside `med91-flasher.app`.

## Hardware & drivers

No J2534 DLL (`op20pt32.dll`) is required.

- **Windows 10/11 (x64):** Works with the existing `openport.sys` driver, `WinUSB` (`openport-winusb`), or Windows' inbox USB serial driver (`usbser.sys`). If Windows reports a blocked, missing, or broken OpenPort driver (Codes 1, 10, 19, 28, 39, 48, or 52), click **Fix OpenPort Driver** in the app header to run the bundled offline `openport-winusb` installer (Microsoft-signed WinUSB driver, compatible with Windows 11 Memory Integrity).
- **macOS (Apple Silicon & Intel):** Plug and play over `/dev/cu.usbmodem*`; no driver install needed.
- **Linux (x64 & arm64):** Uses `/dev/ttyACM*`. Add your user to the `dialout` group (or add a udev rule for USB `0403:cc4d`) if permission is denied.
- **MeatPi WiCAN Pro (USB or wireless):** this build also speaks the WiCAN Pro's own J2534 PassThru server over TCP (port 6809). In the WiCAN web UI enable `J2534 › J2534 settings › Enabled` and set the CAN bus to 500 kbit/s, then connect the WiCAN by USB (network mode, `192.168.82.1`), join its WiFi hotspot (`192.168.80.1`), or — with **Expose on LAN** on — point `MED9_WICAN_HOST=<its LAN ip>` at it. No Windows J2534 driver is needed: the 32-bit `wican_j2534.dll` cannot be loaded by this 64-bit app, so the flasher talks to the same server the driver would. See [docs/WICAN.md](docs/WICAN.md).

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

To bundle the optional offline Windows driver installer in a release, place `openport-winusb-setup.exe` and its MIT `LICENSE` in `drivers\` (or point `MED9_DRIVER_STAGE_DIR` at a folder containing them) before running `tools\build.ps1 release`. They are copied to `build\release\drivers\` automatically when present; local dev builds succeed without them.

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
