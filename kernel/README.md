# mr3audio.sys — unified kernel audio driver (WaveRT PCM + ASIO, ASIO priority)

`mr3audio.sys` is a WDM PortCls driver for the MOONRIVER 3 (VID `35D8`, PID
`43DA`, MI_02 audio function). It exposes a standard Windows WaveRT speaker
endpoint **and** a kernel-DPC ASIO path at the same time, with ASIO priority:

- Normal playback: Windows audio writes to the WaveRT cyclic buffer.
- ASIO start: the driver stops the WaveRT USB pump, switches alt setting /
  clock to the ASIO format (`PCM 16/24/32-bit`, 44.1–384 kHz or Native DSD
  alt 4 up to DSD256), starts the kernel DPC USB pump, and **virtually parks**
  WaveRT (a 2 ms `KTIMER`+DPC advances its play cursor and signals its
  notification events) so `audiodg.exe` / apps do not stall.
- ASIO stop (or process death via `IRP_MJ_CLEANUP`): the driver automatically
  switches the DAC back to the active WaveRT format/clock and restarts the
  WaveRT USB pump. No driver re-binding is needed.

## Files

| File | Purpose |
|---|---|
| `mr3_driver.h` | Internal engine/miniport declarations, hardware constants |
| `usb_engine.cpp` | USBD handle/URB setup, kernel-DPC isochronous pump (ASAP OUT, 8-packet feedback IN), shared-ring consumer, ASIO priority & WaveRT parking timer |
| `wavert.cpp` | `IMiniportWaveRT`/`IMiniportWaveRTStreamNotification` (non-cyclic WaveRT using `IPortWaveRTStream` MDLs), Topology miniport + `KSPROPERTY_JACK_DESCRIPTION` |
| `adapter.cpp` | DriverEntry, PortCls registration, PnP/cleanup safety, `\Device\MoonRiver3Asio` control device + IOCTLs, shared-memory user mapping |
| `guids.cpp` | GUID definitions (including control-device interface class) |
| `../shared/mr3_ioctl.h` | Shared kernel/user ABI (IOCTLs, `MR3_SHARED_HEADER`, stats) |
| `mr3audio.inf` | INF for MI_02 only (HID MI_00/MI_01 stay on HidUsb) |
| `build_kernel.bat` | MSVC/WDK 10.0.26100 build + Inf2Cat + SignTool with local test certificate |
| `install_mr3audio.ps1` | Checks runtime TESTSIGN flag, installs `pkg\mr3audio.inf` and binds MI_02; `-Rollback` restores `usbaudio2` |
| `test_mr3_kernel.py` | Read-only probe for `IOCTL_MR3_GET_CAPS` / `IOCTL_MR3_GET_STATS` |

## Architecture

- **Ring**: 260 KB non-paged buffer mapped into the ASIO client process by
  `IOCTL_MR3_ASIO_MAP` (`MmMapLockedPagesSpecifyCache`). First 4 KB is
  `MR3_SHARED_HEADER` containing write/read cursors, feedback F (Q16.16 stereo
  frames/microframe), underrun/error counters, sample position (updated at
  DISPATCH_LEVEL), QPC timestamp, and telemetry. Payload capacity is 262,128
  bytes (multiple of 24, so 4/6/8-byte frames never straddle the wrap).
- **OUT pump**: `MR3_DEFAULT_URB_RING` (3) × `MR3_DEFAULT_URB_PACKETS` (8
  microframes = 1 ms) URBs are pre-submitted at `IOCTL_MR3_ASIO_START` and
  resubmitted directly from each `OutUrbCompletion` at `DISPATCH_LEVEL` with
  `USBD_START_ISO_TRANSFER_ASAP` (no `StartFrame` arithmetic, no user-mode
  scheduling in the path). Each completion reads from the shared ring, fills
  the next URB, updates stats, and signals the client event when the ring is
  below `NotifyThresholdBytes`.
- **Feedback IN**: 2 alternating URBs × 2 packets on `EP 0x83`, with the same
  ASAP flag. Parsed Q16.16 values are clamped to nominal ±5 % and written to
  `m_FeedbackF` / shared header.
- **WaveRT**: `IMiniportWaveRTStreamNotification`, MDL-backed cyclic buffer,
  `GetPosition` reports PlayOffset = DMA cursor − 4 ms FIFO estimate (0 when
  parked), `GetHWLatency` reports 4 ms FIFO. Event-based notifications are
  signaled from the OUT DPC (or the parking timer while ASIO owns the DAC).
- **Control device**: `IoCreateDeviceSecure` with SDDL
  `D7`/world RWX + system all; `IOCTL_MR3_GET_CAPS`, `GET_STATS`,
  `ASIO_MAP/UNMAP/START/STOP`.
- `EX_RUNDOWN_REF` + `ExWaitForRundownProtectionRelease` guard engine teardown
  on `IRP_MN_REMOVE_DEVICE` / unload.

## Build

Requirements: Windows SDK/WDK 10.0.26100 (km headers, `portcls.lib`,
`usbd.lib`, `usbdex.lib`, `wdmsec.lib`, `stdunk.lib`), MSVC Build Tools 2022
x64, `Inf2Cat`, `SignTool`, and the local test certificate in
`Cert:\LocalMachine\My` (thumbprint `0F4F4F2A92CF8243191BFAD52E7426F5B3AA7E76`).

```bat
cd starter\moonriver3-asio\kernel
build_kernel.bat
```

Output: `pkg\mr3audio.sys`, `pkg\mr3audio.cat`, `pkg\mr3audio.inf`.
`build_kernel.bat` uses `/kernel /O2 /W3 /WX /utf-8`, `link /DRIVER /INTEGRITYCHECK`,
then signs both the `.sys` and the Inf2Cat-generated `.cat` with the local
certificate (SHA-1 `0F4F4F2A92CF8243191BFAD52E7426F5B3AA7E76`).

## Installation prerequisites (IMPORTANT)

Loading this driver requires **kernel test signing** to be active at boot:

```powershell
bcdedit /set testsigning on
# reboot, then:
powershell -ExecutionPolicy Bypass -File install_mr3audio.ps1
python test_mr3_kernel.py
```

`install_mr3audio.ps1` checks the running `CodeIntegrityOptions` TESTSIGN bit
and refuses to touch MI_02 if it is not set. Rollback:
`powershell -File install_mr3audio.ps1 -Rollback` (or
`devcon update C:\Windows\INF\usbaudio2.inf "USB\VID_35D8&PID_43DA&MI_02"`).

### This machine: blocked by anti-cheat

On 2026-12-29 this host could not enable `testsigning` because of a game
anti-cheat policy. Without test signing the self-signed `.sys` fails to load
with **ProblemCode 52 / `0xC0000428`** (CodeIntegrity `VerificationError=7`).
`testsigning` was reverted to `No`, MI_02 restored to `usbaudio2`, and the
unloadable driver package (`oem200.inf`) removed from the DriverStore. Use the
libusbK fallback (`..\moonriver3_asio.dll`) on this machine.

To use this kernel driver without test signing, it must be submitted for
Microsoft attestation signing (requires an EV code-signing certificate and a
Hardware Dev Center account) or tested in a separate VM/clean machine where
test signing is allowed. Do **not** use kernel vulnerable-driver loaders — they
are unsafe and anti-cheat will treat them as cheating.

## Notes / limitations

- The WaveRT miniport supports 16/24/32-bit 44.1–384 kHz stereo PCM.
  Capture is not exposed in this revision (only playback).
- `GetDeviceDescription` is a generic scatter/gather layout; there are no real
  DMA registers (non-cyclic WaveRT via `AllocatePagesForMdl`).
- The driver was compile-/catalog-/sign-verified and reached PnP binding, but
  the kernel streaming code has **not** executed on this host because of the CI
  block above. Treat hardware bring-up as pending until loaded in a
  test-signing environment.
- CMake/Visual Studio project files are not used; everything is built by
  `build_kernel.bat` against the installed WDK.
