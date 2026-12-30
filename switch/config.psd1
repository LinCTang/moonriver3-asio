@{
    # Match prefix; the toggle script and helper use -like "$HardwareId*".
    HardwareId = 'USB\VID_35D8&PID_43DA&MI_02'
    AsioService = 'libusbK'
    PcmService = 'usbaudio2'

    # Optional. Leave empty to auto-detect the installed libusbK driver INF
    # (an oem*.inf in %SystemRoot%\INF that mentions both libusbK and HardwareId).
    # A relative path is resolved against this script directory.
    AsioInf = ''

    # Optional. If empty, devcon.exe is searched next to the scripts and in PATH.
    DevconPath = ''

    # Optional. EX_AM_Exclusive (AMExclusive) keeps its output selection in
    # output_device. When empty, %PUBLIC%\AMExclusive\am-exclusive.ini is used
    # if it exists. Switching modes then keeps that selection in sync:
    # ASIO -> the selected ASIO driver, PCM -> the matching WASAPI endpoint.
    # The helper remembers each mode's last valid selection in
    # am-exclusive-ASIO.txt / am-exclusive-PCM.txt next to the scripts.
    AmExclusiveIni = ''

    # Optional explicit AMExclusive output_device values. Empty means reuse the
    # current value, the value remembered from the previous switch, or
    # auto-detect the matching ASIO driver / WASAPI endpoint.
    AsioOutputDevice = ''
    PcmOutputDevice = ''
}
