"""Quick diagnostic probe for \\.\MoonRiver3Asio (mr3audio.sys IOCTL_MR3_GET_CAPS / GET_STATS)."""
import ctypes
from ctypes import wintypes

GENERIC_READ = 0x80000000
GENERIC_WRITE = 0x40000000
FILE_SHARE_READ = 1
FILE_SHARE_WRITE = 2
OPEN_EXISTING = 3
INVALID_HANDLE_VALUE = ctypes.c_void_p(-1).value

def ctl_code(dev_type, func, method, access):
    return (dev_type << 16) | (access << 14) | (func << 2) | method

FILE_DEVICE_MR3_AUDIO = 0x835D
IOCTL_MR3_GET_CAPS  = ctl_code(FILE_DEVICE_MR3_AUDIO, 0x800, 0, 0)
IOCTL_MR3_GET_STATS = ctl_code(FILE_DEVICE_MR3_AUDIO, 0x805, 0, 0)

class MR3_CAPS(ctypes.Structure):
    _pack_ = 8
    _fields_ = [
        ("AbiVersion", wintypes.ULONG),
        ("HardwareReady", wintypes.ULONG),
        ("CurrentOwner", wintypes.ULONG),
        ("WaveRtActive", wintypes.ULONG),
        ("DefaultUrbPackets", wintypes.ULONG),
        ("DefaultUrbRing", wintypes.ULONG),
        ("MaxPacketSize", wintypes.ULONG),
        ("Reserved", wintypes.ULONG),
    ]

class MR3_STATS(ctypes.Structure):
    _pack_ = 8
    _fields_ = [
        ("CurrentOwner", wintypes.ULONG),
        ("WaveRtActive", wintypes.ULONG),
        ("WaveRtPreempted", wintypes.ULONG),
        ("ActiveAltSetting", wintypes.ULONG),
        ("ActiveClockFreq", wintypes.ULONG),
        ("UrbPackets", wintypes.ULONG),
        ("UrbRing", wintypes.ULONG),
        ("FeedbackF", wintypes.ULONG),
        ("OutSubmits", ctypes.c_uint64),
        ("OutCompletions", ctypes.c_uint64),
        ("OutErrors", ctypes.c_uint64),
        ("OutPacketErrors", ctypes.c_uint64),
        ("FbCompletions", ctypes.c_uint64),
        ("FbValidUpdates", ctypes.c_uint64),
        ("AsioUnderruns", ctypes.c_uint64),
        ("AsioPreemptCount", ctypes.c_uint64),
        ("RingFillBytes", wintypes.ULONG),
        ("RingFillMinBytes", wintypes.ULONG),
        ("RingFillMaxBytes", wintypes.ULONG),
        ("Reserved", wintypes.ULONG),
    ]

OWNERS = {0: "NONE", 1: "WAVERT(PCM)", 2: "ASIO"}

def main():
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.CreateFileW.restype = wintypes.HANDLE
    h = k32.CreateFileW(
        r"\\.\MoonRiver3Asio",
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        None, OPEN_EXISTING, 0, None
    )
    if h == INVALID_HANDLE_VALUE:
        print(f"Cannot open \\\\.\\MoonRiver3Asio (err={ctypes.get_last_error()})")
        return 1
    try:
        caps = MR3_CAPS()
        ret = wintypes.DWORD(0)
        ok = k32.DeviceIoControl(h, IOCTL_MR3_GET_CAPS, None, 0, ctypes.byref(caps), ctypes.sizeof(caps), ctypes.byref(ret), None)
        print(f"GET_CAPS ok={ok} abi={caps.AbiVersion} ready={caps.HardwareReady} "
              f"owner={OWNERS.get(caps.CurrentOwner, caps.CurrentOwner)} waveRt={caps.WaveRtActive} "
              f"defaultUrb={caps.DefaultUrbPackets}x{caps.DefaultUrbRing} maxPkt={caps.MaxPacketSize}")

        stats = MR3_STATS()
        ok = k32.DeviceIoControl(h, IOCTL_MR3_GET_STATS, None, 0, ctypes.byref(stats), ctypes.sizeof(stats), ctypes.byref(ret), None)
        if ok:
            print(f"GET_STATS owner={OWNERS.get(stats.CurrentOwner, stats.CurrentOwner)} "
                  f"waveRt={stats.WaveRtActive} preempted={stats.WaveRtPreempted} "
                  f"alt={stats.ActiveAltSetting} clk={stats.ActiveClockFreq} "
                  f"urb={stats.UrbPackets}x{stats.UrbRing} F={stats.FeedbackF} "
                  f"outSub={stats.OutSubmits} outCmp={stats.OutCompletions} "
                  f"outErr={stats.OutErrors} pktErr={stats.OutPacketErrors} "
                  f"fbUpd={stats.FbValidUpdates} underruns={stats.AsioUnderruns} "
                  f"preemptCnt={stats.AsioPreemptCount} "
                  f"ring={stats.RingFillBytes} (min={stats.RingFillMinBytes}, max={stats.RingFillMaxBytes})")
    finally:
        k32.CloseHandle(h)
    return 0

if __name__ == "__main__":
    raise SystemExit(main())
