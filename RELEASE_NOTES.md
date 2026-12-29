# MOONRIVER 3 ASIO v1.0.0

Released: 2026-12-29

First public release of the MOONRIVER 3 fork of [B5-Software/moondrop-dawn-pro2-asio](https://github.com/B5-Software/moondrop-dawn-pro2-asio).

## Highlights

- **Native DSD64 / DSD128 / DSD256** output through UAC2 alternate setting 4 (`RAW_DATA`, 32-bit subslots), with the UAC2 clock set to `DSD rate / 32`.
- **PCM 16 / 24 / 32-bit**, 44.1–384 kHz through alternate settings 1 / 2 / 3.
- **User-mode libusbK KISO engine** with hardware-feedback pacing from endpoint `0x83`, ASAP-chained 1 ms OUT URBs, FIFO batch reaping, just-in-time ring and `bufferSwitchTimeInfo`.
- **Dropout / jitter hardening** for the libusbK path:
  - default `UrbRing=4`, `JitterMs=2`;
  - exact per-URB ring top-up before filling an outgoing URB;
  - feedback-IN retry backoff and consecutive OUT-error logging/recovery;
  - asynchronous logging (`EnableLog=1` → `%TEMP%\moonriver3_asio.log`).
- **Optional experimental kernel-mode backend** in `kernel/` (WaveRT PCM + kernel-DPC ASIO). It requires test signing and is not required for normal use; the libusbK path is the supported one.
- **Portable one-click ASIO/PCM mode switcher** in `switch/`, with configurable hardware ID/service names and no machine-specific paths.
- Chinese and English documentation, plus upstream credits in `ACKNOWLEDGEMENTS.md`.

## Assets

| Asset | Purpose |
|---|---|
| `moonriver3-asio-v1.0.0-win64.zip` | Driver DLL, install/uninstall scripts, documentation, switch scripts |
| `moonriver3_asio.dll` | Standalone x64 ASIO driver DLL |
| `SHA256SUMS.txt` | SHA-256 checksums for the release assets |

## Requirements

- Windows 10 or 11 x64, MOONDROP MOONRIVER 3 (`VID 35D8 / PID 43DA`).
- Bind audio function **MI_02** to **libusbK** (for example with [Zadig](https://zadig.akeo.ie/)). See `BINDING.md`.
- Put the matching x64 **`libusbK.dll`** next to `moonriver3_asio.dll`. It is not bundled in this release.
- Run `install_asio.bat` as Administrator, then select **MOONDROP MOONRIVER 3 ASIO** in an ASIO 2.3 host.
- The one-click switcher needs Microsoft **DevCon** (`devcon.exe`), which is not bundled. See `switch/README.md`.

## Notes and limitations

- Verified on the development machine under Windows 11 x64 with the libusbK path: PCM 48 kHz/32-bit and native DSD64/DSD128/DSD256 showed zero `glitches` / `underruns` in the recorded runs. Results depend on the host, USB controller, power management and buffer settings; validate your own hardware and software combination.
- `getLatencies()` reports software estimates (ASIO buffer + ring/USB pipeline), not a measured physical loopback latency.
- The kernel backend is experimental. It was compiled and test-signed during development but not enabled on the development machine; keep `testsigning` off and use the libusbK path unless you are deliberately testing that backend.
- The driver DLL is built for x64. No binary signature is provided by this community release.

## License and credits

MIT License. This is a fork of B5-Software's `moondrop-dawn-pro2-asio`; see `LICENSE`, `UPSTREAM_README.md` and `ACKNOWLEDGEMENTS.md`. ASIO is a trademark of Steinberg Media Technologies GmbH. MOONDROP is the trademark of its respective owner; this is an independent community project and is not affiliated with or endorsed by MOONDROP.
