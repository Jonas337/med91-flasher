# Running med91-flasher through a WiCAN PRO (J2534)

Status: **expected to work as-is on current firmware**, with one correction in this
branch. The tool was not hardcoded to the OpenPort — it enumerates the standard
`HKLM\SOFTWARE\PassThruSupport.04.04` registry, sorts OpenPort first, and offers a
driver picker. The only real OpenPort assumption was the ISO15765 TX flag.

## What the tool needs, and what the WiCAN provides

| Requirement | WiCAN PRO | Notes |
|---|---|---|
| 32-bit J2534 v04.04 DLL | `wican_j2534.dll` in `C:\Program Files (x86)\WiCAN\` | the tool is x86, so the 32-bit DLL is the one that matters |
| Registered under `PassThruSupport.04.04` | yes, for 32- and 64-bit tools as `WiCAN` | shows up in the driver combo |
| `PassThruConnect(CAN, 500000)` raw CAN | yes | the tool never uses ISO15765 for TP2.0 |
| `PASS_FILTER` pass-all, `ReadMsgs`/`WriteMsgs` | yes | VW TP2.0 is framed in software over raw CAN |
| `READ_VBATT` (voltage gate) | likely unsupported | treated as "Unavailable" → write still allowed, UI shows `—` |
| `SET_CONFIG` loopback / `CLEAR_RX_BUFFER` | best-effort in the tool | failure is ignored |

## The one incompatibility this branch fixes

`build_tx_msg()` set `ISO15765_FRAME_PAD` (0x40) on **every** write. That is an
OpenPort-specific behaviour: `op20pt32.dll` pads short CAN frames to DLC=8 while
`DataSize` stays the true length. A raw-CAN adapter that validates TxFlags may
reject every write instead.

`is_wican_driver(dll_path)` now detects the WiCAN from the DLL path and opens the
port with `frame_pad = false`; OpenPort keeps the flag exactly as before. Nothing
else about framing changes.

## Setup

1. WiCAN: **J2534 › J2534 settings › Enabled** → Submit. Leave *Expose on LAN* off
   for USB.
2. WiCAN: **Settings › CAN bus › Bit rate = 500 kbit/s** (or the vehicle's rate).
   A mismatch is answered with `ERR_INVALID_BAUDRATE` and every connect fails.
3. PC: run `wican_j2534_setup_1.5.0.exe` (in `drivers/j2534` of the firmware repo)
   and pick the link: USB network mode (`192.168.82.1`, recommended), USB COM,
   WiCAN's own WiFi (`192.168.0.10`), or a custom address.
4. In med91-flasher, open the driver picker and choose **WiCAN**, then Identify.

Firmware matters: builds before **27 October 2026** refused ordinary raw-CAN
frames from tools with their own framing (VW TP2.0) and are reported as
`NotSupported (0x01)`. Update the firmware; the driver is unchanged.

## Troubleshooting map

| Symptom | Likely cause |
|---|---|
| WiCAN absent from the driver list | driver installer not run, or the server is disabled |
| Connect fails `ERR_INVALID_BAUDRATE` | WiCAN bit rate ≠ 500 kbit/s |
| Channel opens, every write fails | old firmware (pre-27-Oct-2026) refusing raw CAN; or a driver that rejects TxFlags |
| Every request times out | firmware before 20-Oct-2026 that expected the bare payload instead of the J2534-1 layout |
| Voltage shows `—` | expected: WiCAN has no `READ_VBATT`; flashing is still permitted |
| Dashboard freezes while connected | *Exclusive bus* on by default — intended |

---

# A3 live-data reference (8P0 907 115 P / MED9.1)

`data/ecu_map.json` maps `8P0907115P` → the **`axx`** measuring profile, so the
Live Data list built into the tool already covers this car's standard blocks.

## What the tool's Live Data is

`data/measuring_axx.json` (467 entries) is `{group, field, name, unit, spec}` —
**VAG measuring blocks** read over KWP2000. It carries labels only; the value
format comes from the block format. This is the same data VCDS shows.

## What the A2L/CCP work adds

The MED9.1 DAMOS exposes channels that are not measuring blocks, with exact
addresses and scaling. Verified on this car's image (project `D915A_44D000`):

| Signal | CPU address | Size | Scaling |
|---|---|---|---|
| `nmot_w` (rpm, fine) | 0x7FD812 | 2 | ×0.25 |
| `nmot` (rpm) | 0x7FC1FB | 1 | ×40 |
| `rl_w` (load) | 0x7FEE5C | 2 | ×0.0234375 |
| `lambts_w` (lambda target) | 0x802C64 | 2 | ÷65536 |
| `lambas` (lambda actual) | 0x7FC56A | 1 | ×0.0078125 |
| `zwout` (ignition) | 0x7FEE10 | 1 | ×0.75 |
| `tabg_w` (EGT) | 0x802E4C | 2 | ×0.01953125 + 50 |
| `pvdk_w` (boost) | 0x7FCA06 | 2 | ×0.0390625 |
| `wkr_tst` (knock retard) | 0x7FC1E8 | 1 | ×0.75 |
| `tmot` (coolant) | 0x7FC6E3 | 1 | ×0.75 − 48 |

These were confirmed against VCDS logs from this car (WOT pulls 2200→6400 rpm,
group 031 lambda target, 003 ignition, 020 knock). The blocks that proved useful:
**003** (ignition/knock), **020** (per-cylinder retard), **031** (lambda target
vs actual).

## Why they are two different tools, not duplicates

- **med91-flasher Live Data** — fast to use, no A2L, but limited to the blocks VAG
  exposes and to the block's built-in resolution.
- **CCP over the WiCAN (this project's `ccptool`)** — reads any A2L channel at its
  exact scaling (including `nmot_w` at 0.25 rpm, boost in mbar, EGT in °C), and
  can stream a DAQ list to the SD card.

For tuning decisions use the measuring blocks for orientation and the CCP channels
where resolution matters (fine rpm, boost, EGT, per-cylinder knock).
