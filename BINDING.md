# Binding MOONRIVER 3 to libusbK

The MoonRiver 3 is a USB composite device with five interfaces grouped into
three functions:

| Function | Interfaces | Owner on a stock Windows install |
|---|---|---|
| HID knob/buttons | IF0 (MI_00) | Windows HID driver |
| HID app control | IF1 (MI_01) | Windows HID driver |
| UAC2 audio function | AC IF2, AS OUT IF3, capture IF4 | `usbaudio2.sys` (MI_02) |

Windows exposes the **whole audio function** (interfaces 2, 3 and 4) as one PnP
device node, `USB\VID_35D8&PID_43DA&MI_02`. It does **not** create an
`MI_03` node. Therefore:

- Bind **Interface 2 (MI_02)** to **libusbK**. The ASIO driver addresses the
  playback streaming interface by its real `bInterfaceNumber` 3 through
  libusbK's `UsbK_SetAltInterface()`.
- Never bind Interface 0 or 1 (HID).
- Binding MI_02 removes this DAC from the normal Windows audio stack while
  libusbK owns it. That is expected; restore it when finished.

The old starter `MoonRiver3_WinUSB.inf` targeted a non-existent `MI_03` node
and used WinUSB rather than libusbK. It has been removed; do not install it.

## Recommended: Zadig

1. Connect MoonRiver 3 with a full-function USB-C cable.
2. Start **Zadig** (2.9 or newer) as Administrator.
3. **Options -> List All Devices**.
4. Select **MOONDROP MOONRIVER 3 (Interface 2)**. Double-check that the
   hardware ID ends in `&MI_02`.
5. Target driver: **libusbK**.
6. Click **Replace Driver**.
7. Unplug and replug the DAC if Windows asks for it. The Windows **MEDIA**
   device named "MOONRIVER 3" should disappear and be replaced by a
   `libusbK devices` node named "MOONDROP MOONRIVER 3 (Interface 2)" or similar.

Check the result:

```powershell
Get-PnpDevice -PresentOnly |
    Where-Object InstanceId -match 'VID_35D8&PID_43DA' |
    Format-Table Status, Class, FriendlyName, InstanceId
```

MI_00 and MI_01 must still be `HIDClass`; the audio node should be
`libusbk devices` with service `libusbK`.

## Restore the Windows USB Audio 2.0 class driver

Device Manager method (recommended):

1. Right-click Start -> **Device Manager**.
2. Expand **libusbK USB Devices** and find the MoonRiver 3 audio function
   (MI_02).
3. Right-click -> **Update driver** -> **Browse my computer** ->
   **Let me pick from a list of available drivers**.
4. Select **USB Audio 2.0** / **USB 音频设备 2.0** and confirm.
5. Replug the DAC if Windows requests it.

The stock Windows sound endpoints should return and HID IF0/IF1 were never
touched.

If you installed a custom locally signed libusbK package, you can find its
published name and remove that package instead:

```powershell
$id = (Get-PnpDevice -PresentOnly |
    Where-Object InstanceId -like 'USB\VID_35D8&PID_43DA&MI_02*').InstanceId
Get-PnpDeviceProperty -InstanceId $id -KeyName DEVPKEY_Device_DriverInfPath
pnputil /delete-driver oemNNN.inf /uninstall /force
```

Then unplug/replug. Do not delete a shared libusbK package that other devices
on the machine still need.

## Fast switching between ASIO and Windows PCM

There is no runtime switch inside Windows: MI_02 must be owned by exactly one
function driver. ASIO requires `libusbK`; normal Windows PCM/WASAPI requires
`usbaudio2`. Switching therefore re-enumerates the audio function. Stop
playback and close Apple Music/AMExclusive (and any other ASIO host) first.

On this PC, a desktop shortcut called **MOONRIVER 3 音频模式** automates this
same rebind; see [desktop-toggle/README.md](desktop-toggle/README.md). The
manual procedure below remains available as a fallback and does not depend on
the helper task.

Both drivers are already installed. Do **not** use Zadig, do not uninstall the
device, and do not delete `oem199.inf` or the test certificate; those remove
the ability to switch back. Use Device Manager's driver list instead:

1. Win+X -> Device Manager. Locate the MOONRIVER 3 audio function:
   - In ASIO mode: under **libusbK USB Devices**, named
     **MOONDROP MOONRIVER 3 (libusbK Audio Function)**.
   - In PCM mode: the MOONRIVER 3 / USB Audio 2.0 node under
     **Audio inputs and outputs** or **Sound, video and game controllers**.
2. Right-click it -> **Update driver** -> **Browse my computer for drivers** ->
   **Let me pick from a list of available drivers on my computer**.
3. Choose:
   - for ASIO: manufacturer **MOONDROP** ->
     **MOONDROP MOONRIVER 3 (libusbK Audio Function)**;
   - for PCM: manufacturer **Microsoft** -> **USB Audio 2.0**.

   If the wanted entry is hidden, clear **Show compatible hardware**.
4. Wait for the USB re-enumeration. If the audio node does not come back after
   a few seconds, unplug/replug the DAC.
5. Reopen Apple Music/AMExclusive. In PCM mode select the normal Windows
   **MOONRIVER 3** output and turn exclusive/ASIO output off. In ASIO mode
   select **ASIO - MOONDROP MOONRIVER 3 ASIO** again. The ASIO entry reports
   `0x8889000F` while `usbaudio2` owns MI_02; that is expected.

Check the current binding:

```powershell
$id = (Get-PnpDevice -PresentOnly |
    Where-Object InstanceId -like 'USB\VID_35D8&PID_43DA&MI_02*').InstanceId
Get-PnpDevice -InstanceId $id |
    Format-List FriendlyName,Service,Class,Status
```

`Service` is `libusbK` in ASIO mode and `usbaudio2` in PCM mode. No output means
the DAC is not plugged in or is powered off.

## Registry knobs

All knobs live under `HKCU\Software\MOONDROP MOONRIVER 3 ASIO` as DWORDs:

| Value | Default | Meaning |
|---|---|---|
| `EnableLog` | 0 | Append to `%TEMP%\moonriver3_asio.log` (session headers, startup, 1 Hz stats; rotates at 4 MiB) |
| `LogVerbose` | 0 | Extra per-feedback logging (avoid for long runs) |
| `PcmFormat` | 32 | PCM wire format: 16 (alt 1), 24 (alt 2), 32 (alt 3) |
| `PcmAlt` / `PcmMode` | - | Old starter knobs; kept for compatibility |
| `PcmSwap` | 0 | Swap left/right for PCM |
| `DsdRev` | 0 | Reverse the 8 DSD bits in every byte |
| `DsdSwap` | 0 | Swap left/right for DSD |
| `UrbPackets` | 8 | Microframes per OUT URB (8/16/24/32/40; 8 = 1 ms) |
| `UrbRing` | 3 | OUT URBs kept in flight (2..16; default 3 ms at ASAP) |
| `UseStartFrame` | 0 | 0 = OUT uses `USBD_START_ISO_TRANSFER_ASAP` (default); 1 = legacy manual `StartFrame` scheduling |
| `LeadFrames` | 3 | Legacy initial USB frame lead when `UseStartFrame=1` (1..16) |
| `JitterMs` | 1 | Base software jitter target in milliseconds (0..50) |

The driver starts with a small adaptive margin. If an ASIO callback or thread
scheduling hiccup drains the ring, it adds up to 20 ms of margin and decays it
again after 10 s of clean audio. The log records `adapt:` lines.

### 2026-12-29 low-latency / stability changes

- OUT URBs now default to `USBD_START_ISO_TRANSFER_ASAP`: the Windows USB stack
  chains the in-flight URBs back-to-back inside the controller ring, so there
  is no per-submit `GetCurrentFrameNumber()` IOCTL and no `StartFrame` resync
  cliff. `UseStartFrame=1` restores the old manual scheduling.
- The steady-state software ring is just-in-time: `target = max(1 ms, one URB)`
  instead of `max(one ASIO block, 2 ms)`. After a completion only the data
  needed for the next URB is topped up.
- Completed OUT URBs are reaped in strict FIFO order, in one batch per wake-up,
  and resubmitted before statistics/logging.
- The streaming thread now runs at `AVRT_PRIORITY_CRITICAL` (fallback
  `THREAD_PRIORITY_TIME_CRITICAL`), sets `timeBeginPeriod(1)`, and uses an
  async lock-free log queue drained by a low-priority background thread — the
  audio thread never calls `fprintf/fflush` while `EnableLog=1`.
- `bufferSwitchTimeInfo` (with valid systemTime/samplePosition/sampleRate) is
  supported when the host negotiates it; `getSamplePosition()` now returns
  nanoseconds in `ASIOTimeStamp`.
- Default ASIO preferred buffer is now 64/128/256/512 samples for
  ≤48/≤96/≤192/≤384 kHz; minimum 64, granularity 64. `getLatencies()` is
  recalculated from the new just-in-time ring + in-flight USB pipeline.
- The feedback IN endpoint stays on explicit `StartFrame` with 8 packets per
  URB: on libusbK, ASAP/smaller IN URBs completed immediately with zero payload.
- A unified kernel-mode driver (`kernel/mr3audio.sys`: WaveRT PCM + kernel-DPC
  ASIO + ASIO priority arbitration) is included as experimental source. It
  requires test signing and was not enabled on the development machine, so
  the working, supported path remains libusbK + this DLL. See `kernel/README.md`.

### Intermittent dropouts / crackles

`underruns=0` only means the software ring never emptied. In legacy
`UseStartFrame=1` mode the USB service thread can still miss one or more start
frames, which sounds like a short dropout or click while both `underruns` and
`glitches` stay zero. With the default ASAP scheduling that manual resync no
longer exists, so `resyncs/gapFrames` stay 0 by construction and the numbers to
watch are `underruns`, `glitches`, `outErr` and `cbSlow`. The 1 Hz `stat` and
`teardown` lines include:

- `resyncs`, `gapFrames`, `maxGap`: how often URB submission had to jump
  forward, the total skipped 1 ms USB frames, and the worst single gap.
  Each occurrence before the per-session limit also writes `schedLate:` with a
  local timestamp and the expected/current/new StartFrame values.
- `cbSlow` / `maxCbUs`: number of `bufferSwitch` callbacks (including the
  packing copy) taking more than 1 ms, and the worst callback time. Each slow
  callback writes `cbSlow:` with its local timestamp.
- `streamStart:` / `streamEnd:` give local start/stop times so a reported
  wall-clock time can be matched to the log.

The log is appended across ASIO restarts and rotated at 4 MiB (`*.old`). Since
the 2026-12-29 build, `EnableLog=1` writes through a 128-slot non-blocking
queue to a background thread, so the real-time thread never waits on disk.

If resyncs appear together with `cbSlow` events, the host's `bufferSwitch` is
blocking the USB service thread. If resyncs appear without slow callbacks, the
stall is elsewhere (OS scheduling or the USB stack). If neither appears while
the user hears a dropout, look at the application/source side and the USB
cabling/port.

## Troubleshooting ASIO output in Apple Music / AMExclusive

If Apple Music is configured for exclusive **ASIO · MOONDROP MOONRIVER 3 ASIO**
output while MI_02 is on the stock Windows `usbaudio2` driver, the ASIO driver
cannot open the device. `init()` returns false and the app surfaces a generic
device-unavailable error such as `0x8889000F`.

- For ASIO playback, MI_02 must be bound to libusbK as described above; the
  selected ASIO output device and channels 1/2 can stay unchanged.
- If the app has already failed once, click OK and retry the song, or fully
  restart Apple Music so it reopens the ASIO device.
- For normal Windows audio without ASIO, restore `usbaudio2` and select a
  **WASAPI · 扬声器 (MOONRIVER 3)** device in the app instead of the ASIO entry.
- With `EnableLog=1`, a successful ASIO start writes the
  `alt=... altOk=1 ... clkOk=1` line to `%TEMP%\moonriver3_asio.log`.
