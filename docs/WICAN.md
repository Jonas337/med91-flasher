# WiCAN Pro (native TCP transport)

`med91-flasher` can drive a **MeatPi WiCAN Pro** through the WiCAN's own J2534
PassThru server on TCP (port 6809) — over USB, over the WiCAN's WiFi hotspot, or
over your LAN. No Windows J2534 DLL and no driver installer are needed.

## Why TCP and not `wican_j2534.dll`

* v1.2.0 is a **64-bit** app. The WiCAN Windows J2534 driver is a **32-bit**
  `wican_j2534.dll` (x86; the installer registers it in both registry views, but
  both point at the same x86 DLL). A 64-bit process cannot load it.
* The DLL itself is only a client of the WiCAN's device-side J2534 server: it
  speaks the documented *WiCAN Pro J2534 PassThru wire protocol* (TCP 6809, USB
  CDC-ACM or BLE). `src/link/private/wican_can_port.cpp` implements the TCP
  binding of wire version 1 directly.
* That is the same `CanPort` seam the native OpenPort 2.0 driver uses
  (`src/link/private/can_port.hpp`), so it works on Windows x64, Linux and
  macOS, and OpenPort behaviour is unchanged: `make_link_host()` offers OpenPort
  choices first, then the WiCAN.

## Setup

1. WiCAN web UI → **J2534** page → enable the J2534 server
   (`j2534_server.enabled`, **off by default**) → save.
2. WiCAN web UI → **CAN bus** → bit rate **500 kbit/s**.
3. Firmware: a v6 build with the J2534 server and raw-CAN forwarding
   (dev-v6 `6.0.0-beta.17`, build `1a299cd`, 2026-12-06 or later).
4. Network — one of:

| Link | Where | How it shows up |
|---|---|---|
| **USB cable, network mode** (recommended) | WiCAN is `192.168.82.1` | `WiCAN Pro (192.168.82.1)` — auto-detected |
| **Wireless — WiCAN's own WiFi hotspot** | join the WiCAN AP; it is `192.168.80.1` | `WiCAN Pro (192.168.80.1)` — auto-detected |
| **Wireless — WiCAN on your LAN** (WiFi station mode) | WiCAN's LAN address; enable **Expose on LAN** on the J2534 page | set `MED9_WICAN_HOST` (below) |

For a WiCAN on your LAN set the address for the session (or permanently in your
environment):

```powershell
$env:MED9_WICAN_HOST = "192.168.178.50"   # its LAN IP, or a hostname; "ip:port" works too
$env:MED9_WICAN_PORT = "6809"             # optional; default 6809
```

5. Open med91-flasher: the cable picker lists **WiCAN Pro (<ip>)** next to any
   OpenPort 2.0 cable. With no OpenPort attached it is selected automatically.
   Press **Identify** (read-only) first.

Nothing to install on the PC: the `wican_j2534_setup_1.11.0.exe` driver is not
used by this app (install it only if you also use other J2534 tools).

## What is implemented

* `src/link/private/wican_wire.hpp` (+ the codec in `wican_can_port.cpp`) — the
  wire protocol: 12-byte framing header, PASSTHRU_MSG head, and the payload
  builders for HELLO, OPEN, CONNECT(CAN 500k), START_FILTER(PASS), WRITE_MSGS,
  START_PERIODIC, STOP_PERIODIC, IOCTL(READ_VBATT), DISCONNECT, CLOSE; RX_MSG /
  ACK parsing.
* `src/link/private/wican_can_port.cpp` — the TCP `CanPort`:
  * endpoint ids are `wican:<host>:<port>`; `make_wican_host()` probes the
    candidates (env override `MED9_WICAN_HOST`; else `192.168.82.1` then
    `192.168.80.1`) with a short TCP connect and lists the reachable one as
    `WiCAN Pro (<host>)`.
  * `merge_hosts()` / `make_link_host()` combine the OpenPort host and the
    WiCAN host (`link.cpp` uses `make_link_host()`). `open("wican:…")` routes to
    the WiCAN host; every other id goes to the OpenPort host.
  * `read_vbatt` uses the device's READ_VBATT ioctl (driver ≥1.7 / current
    firmware reports the measured voltage); if the firmware answers
    "not supported" the voltmeter is reported *unavailable*, which still allows
    a write (same rule as the OpenPort).
  * raw CAN: every `WRITE_MSGS` message carries `tx_flags = 0` (no
    `ISO15765_FRAME_PAD` — that is an ISO15765/OpenPort quirk, never used here),
    data = `[4-byte BE CAN id][frame]`, data_size = 4 + frame length.
  * while a port is open, `probe()` reports the active endpoint without opening
    a second TCP connection — the WiCAN serves **one tester at a time** and
    queues a second connection.
  * echo backstop ring + `rx_status` TX_MSG_TYPE filter, like the OpenPort port.
* `link.cpp`: default host is `make_link_host()`.
* `tests/wican_tests.cpp`: frame/codec layout, ACK/RX decoding, the
  `tx_flags == 0` guarantee, PASS filter layout, periodic payload, `merge_hosts`
  ordering/routing, offline-safe probe, dead endpoint behaviour.

During development the port was also driven end-to-end against a
protocol-faithful fake WiCAN server on loopback (probe → open handshake →
WRITE_MSGS → RX_MSG → READ_VBATT → periodic → CLOSE), including through
`make_link_host()`.

## Building WiCAN-only (without the openport2 submodule)

The native OpenPort 2.0 backend needs the `third_party/openport2` submodule. If
it is not available, the build still works:

```powershell
powershell -ExecutionPolicy Bypass -File tools\build.ps1 release   # or:
cmake -S . -B build\wican -G Ninja -DMED9_BUILD_UI=ON -DMED9_BUILD_OPENPORT=OFF ...
```

`MED9_BUILD_OPENPORT` (default ON) is switched off automatically when
`third_party/openport2/CMakeLists.txt` is missing. The build then compiles
`src/link/private/openport_stub.cpp` instead of `openport_can_port.cpp`: the
OpenPort host reports no cable ("OpenPort 2.0 support is not built in"), and
the **WiCAN Pro TCP transport is the only adapter**. Test targets are disabled
in that mode (they exercise the openport2 backend).

## Limits and notes

* **Not yet tested against a real WiCAN / car** at the time of writing: the
  protocol is implemented from `J2534_WIRE_PROTOCOL.md` and the
  `j2534_server` source in `wican-components`.
* Wire version **1** only. v2 adds `EVENT` frames and SAE status numbers; it is
  not needed for raw CAN.
* One tester at a time. If another J2534 tool (e.g. the old 32-bit flasher
  using the WiCAN driver) is attached, the WiCAN queues our connection and the
  HELLO times out — close the other tool and retry.
* No content gate on the device (firmware 2026-10-27+): the WiCAN forwards raw
  CAN as sent, which is what VW TP 2.0 needs.
* **Wi-Fi adds jitter.** The TP 2.0 layer gives a write frame a 100 ms ACK
  budget; for flashing prefer the USB cable / network mode. Live data and fault
  codes are fine over WiFi.
* `allow_lan` is **off** by default: TCP connections from the shop LAN (WiFi
  station / USB-Ethernet) are refused until you enable **Expose on LAN** on the
  J2534 page. USB network mode and the WiCAN's own AP are always accepted.
  There is no authentication on the wire — enable `allow_lan` only on a network
  you trust.
* Diagnostic live data via WiCAN still goes through the same KWP2000 / TP 2.0
  code as an OpenPort cable; the WiCAN is only a different raw-CAN carrier.

## Troubleshooting

| Symptom | Likely cause |
|---|---|
| No `WiCAN Pro (…)` entry in the cable list | J2534 server not enabled on the WiCAN (`J2534 › J2534 settings › Enabled`), not on the WiCAN's network, or (LAN) **Expose on LAN** is off / wrong `MED9_WICAN_HOST` |
| Open fails: "WiCAN did not answer HELLO within 2500 ms" | another tester is attached (the WiCAN queues a second connection), or the WiCAN's J2534 server is disabled |
| `ERR_INVALID_BAUDRATE` (`0x18`) | WiCAN CAN bus is not at 500 kbit/s — set it in the WiCAN CAN page |
| `ERR_DEVICE_IN_USE` (`0x1A`) | another J2534 tester is connected |
| `ERR_NOT_SUPPORTED` on READ_VBATT | old firmware; the tool reports voltage unavailable and still allows Identify/write |
| Writes time out but reads work | faulty bus wiring / ECU not powered, or Wi-Fi latency; try USB network mode |
| No WiCAN entry on Linux/macOS | check the machine is on 192.168.82.1 or 192.168.80.1 (or set `MED9_WICAN_HOST`); firewall rules for TCP 6809 |
