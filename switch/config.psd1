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
}
