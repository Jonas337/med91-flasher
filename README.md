# MED9.1 Flasher (`med91-flasher`)

64-bit desktop tool for Bosch MED9.1 ECUs over a **WiCAN Pro**, a **Tactrix OpenPort 2.0**, or any other interface with a **J2534 driver**.

Built in C++20 with **Qt 6.8**. Windows releases are linked statically: `med91-flasher.exe`, an optional helper for 32-bit J2534 drivers, and the `data/` folder.

![MED9.1 Flasher](docs/screenshot.png)

## Features

- **Calibration-only flashing** (`0x1C0000..0x1F0000`, 192 KB) from a 2 MB MED9.1 binary, with automatic 132-descriptor checksum verification/correction, battery-voltage check, and progress/log view
- **Live Data** with a searchable picker, presets, limits with colour alerts, numbered recordings, and optional KWP2000 Fast Timing (`0x83`)
- **Fault Codes** for reading DTCs, viewing freeze frames, and clearing fault memory with automatic re-read
- **Automatic hot-plug detection** with interface selection

## Download

Prebuilt binaries are available on the [Releases](https://github.com/RazAlonn/med91-flasher/releases) page. On Windows, keep the `data/` folder (and optional `drivers/` folder if included) next to `med91-flasher.exe`; on Linux, keep `data/` next to `med91-flasher`; on macOS, `data/` is bundled inside `med91-flasher.app`.

## Interfaces

Pick the interface at the top of the main window. **Auto** finds an OpenPort 2.0 or a WiCAN Pro on USB. J2534 drivers and a WiCAN on Wi-Fi are only used when you pick them; the program remembers that choice.

### WiCAN Pro

The program talks to the WiCAN's J2534 server directly, so no driver is needed. On the WiCAN's web page:

1. **J2534 > J2534 settings > Enabled**, then **Submit** (it restarts).
2. **CAN bus > Bit rate** to 500 kbit/s. *Automatic* can fail with an ECU that stays silent until it is asked.
3. Choose how it reaches the PC:

| Connection | WiCAN setting | In the interface list |
|---|---|---|
| USB, COM port | USB > Connector role *Device*, class *CDC serial* | `WiCAN Pro (USB, COM7)`, found by Auto |
| USB, network | USB > Connector role *Device*, class *CDC-NCM* | `WiCAN Pro (USB network)`, found by Auto |
| Its own Wi-Fi | - | `WiCAN Pro (Wi-Fi, ...)` once the PC has joined it |
| Your network | J2534 > *Expose on LAN* on | `WiCAN Pro at another address...` |

Use USB for writing a calibration. The WiCAN serves one program at a time. Firmware from before 27 October 2026 refuses some frames unless *Allow ECU flashing* is on; update it.

### J2534 drivers (Windows)

Every installed J2534 v04.04 driver with CAN support is listed as `J2534: <name>`, 32-bit and 64-bit alike. That includes the WiCAN driver from MeatPi and the OpenPort 2.0 driver (`op20pt32.dll`). The 32-bit ones need the helper `med91-j2534-bridge.exe` next to `med91-flasher.exe`. Without 32-bit drivers you can leave it out: the native WiCAN Pro connection and 64-bit drivers do not use it.

### OpenPort 2.0 (native)

Builds that include the `openport2` library need no J2534 driver:

- **Windows 10/11 (x64):** Works with the existing `openport.sys` driver, `WinUSB` (`openport-winusb`), or Windows' inbox USB serial driver (`usbser.sys`). If Windows reports a blocked, missing, or broken OpenPort driver (Codes 1, 10, 19, 28, 39, 48, or 52), click **Fix OpenPort Driver** in the app header to run the bundled offline `openport-winusb` installer (Microsoft-signed WinUSB driver, compatible with Windows 11 Memory Integrity).
- **macOS (Apple Silicon & Intel):** Plug and play over `/dev/cu.usbmodem*`; no driver install needed.
- **Linux (x64 & arm64):** Uses `/dev/ttyACM*`. Add your user to the `dialout` group (or add a udev rule for USB `0403:cc4d`) if permission is denied.

## Live Data

![Live Data with limits](docs/live-data.png)

- **Presets** store a list of measurements together with their limits. After changing either, press *Save*. Switch between presets at any time except during a recording; live data restarts by itself. A preset finds its measurements by name, so it also works on another engine code, and tells you what that ECU does not have.
- **Limits** (double-click a row) turn a measurement yellow, then orange, then flashing red. Each measurement can have a lower bound, an upper bound, or both. The banner shows the worst one in large letters. Every sample counts, even a spike between two screen updates, and red stays on for two seconds.
- **Measuring Blocks** counts the blocks the ECU is asked for. Each block is a request of its own, so two blocks halve the sample rate and three bring it down to a third. Up to four values from the same block cost nothing extra; point at the counter to see which blocks are active.
- **RAM** (button above the list) reads values straight from the ECU's memory instead of its measuring blocks. One request returns up to 20 values, so a long list stays about as fast as a single measuring block, and the steps are finer (engine speed in 1 rpm instead of 40). The two sources keep their own lists, and every preset remembers its source. It includes values that the blocks do not show, such as component protection lambda, low fuel pressure target, and all rail pressure values. RAM addresses belong to one ECU software: so far 8P0907115P with software 1037389074 ([adding another](#ram-addresses)). The program checks that number in the ECU before it reads anything. Use measuring blocks for any other ECU.
- **Record** starts a run and stops it again. With the name `log.csv` the runs become `log.csv`, `log_2.csv`, `log_3.csv`, and so on. Existing files are never overwritten.
- **Format** chooses between the original CSV layout and one that opens directly in [ECUxPlot](https://github.com/nyetwurk/ECUxPlot). The ECUxPlot layout needs *Engine Speed (G28)* in the list and holds numbers only.

Presets and settings are kept in `%LOCALAPPDATA%\MED9.1 Flasher` on Windows.

### RAM addresses

`data/memory_variables.json` lists the values for each known ECU software, with the addresses from its A2L file. To add another software, add a table to `tables`. The numbers below are made up:

```json
{"tables": [{
  "software": "1037000000",
  "part_numbers": ["1K0907115X"],
  "check": {"address": "0x010000", "text": "1037000000"},
  "variables": [
    {"name": "Engine Speed (G28)", "symbol": "n_w", "address": "0x7F1000", "bytes": 2, "signed": false, "scale": 0.25, "offset": 0, "unit": "/min", "decimals": 0},
    {"name": "Oil Temperature", "symbol": "t_oil", "address": "0x7F1002", "bytes": 1, "scale": 1, "offset": -60, "unit": "°C", "invalid": 255}
  ]
}]}
```

- `check` is a text in the ECU's program that only this software has at this address, such as its software number.
- The value shown is `raw * scale + offset`. `invalid` is the raw value that means "no signal".
- Use the measuring block names where the value is the same, so that ECUxPlot recognises the columns.

## Building from source

The native OpenPort 2.0 driver is the submodule `third_party/openport2`, whose repository is not public. Without it, clone normally: the build leaves that driver out, and an OpenPort 2.0 works through its J2534 driver instead. With access, add `git submodule update --init`.

### Windows (x64)

Requires Visual Studio 2022 (C++ x64 tools), CMake 3.25+, Ninja, `clang-tidy`, and Python 3.

```powershell
# One-time static Qt 6.8.3 x64 (/MT) build (skipped if already present or MED9_QT_PREFIX is set)
powershell -ExecutionPolicy Bypass -File tools\build-qt.ps1

# Run unit & simulator tests under AddressSanitizer
powershell -ExecutionPolicy Bypass -File tools\build.ps1 asan

# Run clang-tidy checks
powershell -ExecutionPolicy Bypass -File tools\build.ps1 tidy

# Build standalone 64-bit release executable + 32-bit J2534 helper + staged data/
powershell -ExecutionPolicy Bypass -File tools\build.ps1 release

# The same without the helper
powershell -ExecutionPolicy Bypass -File tools\build.ps1 release -NoJ2534Helper
```

Release output is written to `build\release\`: `med91-flasher.exe`, `med91-j2534-bridge.exe`, and `data\`.

To bundle the optional offline Windows driver installer in a release, place `openport-winusb-setup.exe` and its MIT `LICENSE` in `drivers\` (or point `MED9_DRIVER_STAGE_DIR` at a folder containing them) before running `tools\build.ps1 release`. They are copied to `build\release\drivers\` automatically when present; local dev builds succeed without them.

### macOS & Linux

Requires CMake 3.25+, Ninja, Qt 6.4+ (`brew install qt@6` on macOS, `qt6-base-dev` on Debian/Ubuntu), and `clang-tidy`.

```bash
# Run unit & simulator tests under ASan + UBSan
bash tools/build.sh asan

# Run clang-tidy checks
bash tools/build.sh tidy

# Build release application
bash tools/build.sh release
```
