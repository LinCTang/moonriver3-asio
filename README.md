# MOONRIVER 3 ASIO

[简体中文](zh_readme.md)

Native DSD / PCM ASIO 2.3 driver for **MOONDROP MOONRIVER 3** (USB `VID 35D8 / PID 43DA`) on Windows x64.

This project is a fork of [B5-Software/moondrop-dawn-pro2-asio](https://github.com/B5-Software/moondrop-dawn-pro2-asio), adapted for the MOONRIVER 3. The original project's README is kept as `UPSTREAM_README.md`.

## Features

- **Native DSD64 / DSD128 / DSD256** through UAC2 alternate setting 4 (`RAW_DATA`, 32-bit subslots). The UAC2 clock is set to `DSD rate / 32`.
- **PCM 16 / 24 / 32-bit**, 44.1–384 kHz through alternate settings 1 / 2 / 3.
- **Hardware feedback pacing** from USB endpoint `0x83`.
- **User-mode libusbK KISO engine** (the tested path):
  - ASAP-chained 1 ms OUT URBs with FIFO batch reaping;
  - just-in-time software ring and direct frame packing;
  - `AVRT_PRIORITY_CRITICAL`, `timeBeginPeriod(1)`, asynchronous logging;
  - `bufferSwitchTimeInfo` support and nanosecond timestamps.
- **libusbK jitter/dropout hardening** in this fork:
  - user-mode defaults `UrbRing=4`, `JitterMs=2` (kernel path keeps 3 / 1);
  - exact per-URB ring top-up before filling an outgoing URB;
  - feedback-IN retry backoff and consecutive OUT-error logging/recovery.
- **Optional experimental kernel-mode backend** in `kernel/` (`mr3audio.sys`: WaveRT PCM + kernel-DPC ASIO with ASIO priority). It needs test signing and is not required or enabled by default. See `kernel/README.md`.
- HID interfaces 0 and 1 are left on the stock Windows HID driver.

The user-mode **libusbK** path is the supported and hardware-tested path.

## Requirements

- Windows 10 or 11 x64, MOONDROP MOONRIVER 3.
- The audio function **MI_02** bound to **libusbK**. Read `BINDING.md` before binding.
- The matching x64 `libusbK.dll` next to the built ASIO DLL (the installer checks for it). It is not bundled here; install libusbK with [Zadig](https://zadig.akeo.ie/) or from the libusbK distribution and copy `libusbK.dll` beside `moonriver3_asio.dll`.
- Build: Visual Studio Build Tools (MSVC x64) **or** MinGW-w64 g++ 8.1+.

## Build

```bat
build_asio.bat
```

The script uses MinGW if found, otherwise locates MSVC through `vswhere`. MSVC builds with `/MT` (no VC runtime needed). Manual commands are in the script and in the commit history.

## Install

1. Close ASIO hosts and Apple Music/AMExclusive.
2. Bind the audio function **MI_02** (not MI_03) to **libusbK** as described in `BINDING.md`.
3. Put `libusbK.dll` next to `moonriver3_asio.dll`.
4. Run `install_asio.bat` as Administrator. It registers the x64 in-process COM server.
5. In an ASIO 2.3 host select **MOONDROP MOONRIVER 3 ASIO**.

`uninstall_asio.bat` removes the COM registration. Restore Windows audio by binding MI_02 back to `usbaudio2` (see `BINDING.md`).

## Formats and ASIO usage

| Output | ASIO sample rate | ASIO channel buffer type | USB setting |
|---|---|---|---|
| PCM 16/24/32-bit | 44100–384000 | Int16/Int24/Int32 LSB (`PcmFormat` = 16/24/32) | Alt 1 / 2 / 3 |
| DSD64 | 2822400 | `ASIOSTDSDInt8MSB1` (33) | Alt 4, clock 88200 |
| DSD128 | 5644800 | `ASIOSTDSDInt8MSB1` (33) | Alt 4, clock 176400 |
| DSD256 | 11289600 | `ASIOSTDSDInt8MSB1` (33) | Alt 4, clock 352800 |

For native DSD, a host must:

1. Call `setSampleRate()` with `2822400`, `5644800` or `11289600`.
2. Optionally call `future(kAsioSetIoFormat, ...)` with `kASIODSDFormat`; the driver also derives DSD mode from the DSD sample rate.
3. Create two output buffers with `getBufferSize()` sizes in **DSD bits** (multiple of 32; tested 8192 / 16384 / 32768). `preferred` is about 2 ms.
4. Fill each channel's buffer MSB-first, 8 DSD bits per byte. `DSF` files store LSB-first; reverse the bits before sending unless the `DsdRev` registry knob is set.
5. Call `start()`. `getChannelInfo()` reports `ASIOSTDSDInt8MSB1`.

`getLatencies()` returns software estimates (ASIO buffer + ring/USB pipeline), not a measured physical loopback latency.

## Diagnostics and knobs

Set DWORD `EnableLog=1` under `HKCU\Software\MOONDROP MOONRIVER 3 ASIO`. The driver writes `%TEMP%\moonriver3_asio.log` (rotated at 4 MiB). Useful knobs:

| Knob | Default | Meaning |
|---|---|---|
| `PcmFormat` | 32 | 16 / 24 / 32-bit PCM container (Alt 1/2/3) |
| `UrbRing` | 4 (libusbK), 3 (kernel) | 1 ms URBs kept in flight |
| `JitterMs` | 2 (libusbK), 1 (kernel) | extra software ring headroom |
| `UrbPackets` | 8 | packets per URB |
| `DsdRev` | 0 | bit-reverse DSD bytes (for LSB-first sources) |
| `DsdSwap` | 0 | swap left/right in DSD mode |
| `PcmSwap` | 0 | swap left/right in PCM mode |

`BINDING.md` contains binding, switching between PCM (usbaudio2) and ASIO (libusbK), troubleshooting, and engine details.

## One-click ASIO / PCM mode switch

The optional [switch](switch/README.md) folder contains a portable helper-task based switcher: it reads the device's current service and switches between `libusbK` (ASIO) and `usbaudio2` (PCM). Besides the toggle, it creates direct ASIO and PCM shortcuts. If EX_AM_Exclusive is installed, the helper also updates its `output_device` to match the selected mode (the ASIO driver or the matching WASAPI endpoint) and remembers the last valid choice for each mode. Paths are taken from the current user's Desktop, `%ProgramData%` and `%PUBLIC%`; the hardware ID, service names, libusbK INF and DevCon path are configurable. It does not bundle libusbK binaries or DevCon.

## Verification notes

Development tests on Windows 11 x64 with the libusbK user-mode path recorded zero `glitches` / `underruns` for PCM 48 kHz/32-bit and for native DSD64, DSD128 and DSD256. The exact results depend on the host, USB controller, power management and buffer settings; validate your own combination.

## License and credits

MIT. See [`LICENSE`](LICENSE), [`ACKNOWLEDGEMENTS.md`](ACKNOWLEDGEMENTS.md) and [`UPSTREAM_README.md`](UPSTREAM_README.md).

This project is a fork of [B5-Software/moondrop-dawn-pro2-asio](https://github.com/B5-Software/moondrop-dawn-pro2-asio) by B5-Software. Thanks to the upstream author and contributors for the original driver architecture, ASIO implementation and libusbK transport. This fork adapts the driver to the MOONRIVER 3, adds the libusbK hardening, the optional kernel backend and the portable mode switcher. ASIO is a trademark of Steinberg Media Technologies GmbH; ASIO SDK headers remain under their original terms.
