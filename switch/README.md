# ASIO / PCM 一键切换

这是一个可移植的“一键切换 MOONRIVER 3 音频模式”脚本，包含：

- `toggle.ps1`：桌面入口。读取设备当前服务名，带 `-Target ASIO` 或 `-Target PCM` 时切到指定模式；不带参数时在两者间切换：
  - `libusbK`（ASIO）→ `usbaudio2`（PCM）
  - `usbaudio2`（PCM）→ `libusbK`（ASIO）
- `request.ps1`：以当前用户向 SYSTEM 助手发送请求并等待结果。
- `helper.ps1`：由计划任务运行的 SYSTEM 助手。只接受固定的 `ASIO` / `PCM` 请求，不执行请求文件中的任意命令。
- `Install-Toggle.ps1` / `Uninstall-Toggle.ps1`：安装或移除助手任务、运行时文件和桌面快捷方式。
- `config.psd1`：硬件 ID、服务名和路径配置。

## 通用性

- 不使用固定的 `E:\Desktop`、用户名或 `C:\Users\Public` 路径：快捷方式放当前用户桌面，运行时放 `%ProgramData%\MoonRiver3Switch`，请求文件放 `%PUBLIC%\MoonRiver3Switch`。
- 默认硬件 ID 是 MOONRIVER 3 音频功能 `USB\VID_35D8&PID_43DA&MI_02`（前缀匹配）；可在 `config.psd1` 改为其它设备，并同时设置 `AsioService` / `PcmService`。
- 不随仓库分发 libusbK 二进制或签名证书。助手会自动在 `%SystemRoot%\INF\oem*.inf` 里寻找同时匹配 `libusbK` 和硬件 ID 的已安装驱动包；也可以用 `Install-Toggle.ps1 -AsioInf <INF 路径>` 显式提供（会同时复制同目录的 `.inf/.sys/.cat`）。
- 不随仓库分发 Microsoft DevCon。安装时用 `-DevconPath` 指定，或把 `devcon.exe` 放到脚本目录，或从 PATH 中查找。缺少 DevCon 时助手会明确报错，不会执行不完整的驱动切换。
- 切换前须停止播放，并完全退出 Apple Music（连同后台 `AMPLibraryAgent`、`am-exclusive-broker`）；设备被占用时 Windows 无法可靠地重新绑定驱动。若检测到这些进程仍在运行，快捷方式会弹窗提醒，不会悄悄切换。

## 首次准备

1. 用 [Zadig](https://zadig.akeo.ie/) 或 libusbK 发行包，至少为目标设备安装过一次 libusbK，使 Windows 驱动库里有可复用的 `oem*.inf`。如果设备当前已经是 `libusbK` 或之前安装过，通常无需手动指定 INF。
2. 准备 `devcon.exe`（Windows Driver Kit 包含；也可放到脚本目录）。
3. 以管理员身份打开 PowerShell，进入本目录：

```powershell
.\Install-Toggle.ps1 -DevconPath 'C:\path\to\devcon.exe'
# 可选：显式指定 libusbK INF；否则自动从驱动库查找
# .\Install-Toggle.ps1 -DevconPath 'C:\path\to\devcon.exe' -AsioInf 'C:\path\to\libusbK.inf'
```

安装会创建：

- `%ProgramData%\MoonRiver3Switch\`：脚本、配置、可选驱动包/DevCon；
- SYSTEM 计划任务 `MoonRiver3SwitchHelper`（开机 + 登录触发）；
- 当前用户桌面上的三个快捷方式（都带 `toggle.ico` 图标）：
  - `MOONRIVER 3 Audio Mode.lnk`：在 ASIO / PCM 之间切换；
  - `MOONRIVER 3 - ASIO.lnk`：直接切到 ASIO；
  - `MOONRIVER 3 - PCM.lnk`：直接切到 PCM。

点击桌面快捷方式即可切换，不需要逐次 UAC；切换成功后有托盘提示，失败会弹窗说明原因。使用直接指定模式的快捷方式可以避免连续点击切换按钮时又切回原模式。

## 配置

`config.psd1` 默认值：

```powershell
@{
    HardwareId = 'USB\VID_35D8&PID_43DA&MI_02'
    AsioService = 'libusbK'
    PcmService = 'usbaudio2'
    AsioInf = ''
    DevconPath = ''
    AmExclusiveIni = ''
    AsioOutputDevice = ''
    PcmOutputDevice = ''
}
```

`AsioInf` 和 `DevconPath` 可由安装脚本自动写入；相对路径相对于脚本所在目录解析。

## AMExclusive 输出设备同步

如果 `%PUBLIC%\AMExclusive\am-exclusive.ini` 存在，助手在切换驱动后会把该文件的 `output_device` 一起切到当前模式：

- ASIO → 已保存的 ASIO 输出项（如 `asio:{CLSID}/0/1`）；
- PCM → MOONRIVER 3 对应的 WASAPI 端点。

助手会分别记住两种模式最后一次有效的选择（`am-exclusive-ASIO.txt`、`am-exclusive-PCM.txt`），所以用户选择过的 ASIO 声道不会被重置。没有已保存值时会用 `AsioOutputDevice` / `PcmOutputDevice`，两者为空时自动检测 ASIO 驱动和匹配硬件 ID 的当前 WASAPI 端点。此集成只写 `output_device`，不改 `mode`、`period_100ns`、`allow_resampling`；也不会在未安装 AMExclusive 时创建配置。

Apple Music 打开时会加载并缓存输出设备，因此必须在切换前完全退出；切换完成后重新打开 Apple Music，AMExclusive 才会读取新的 `output_device`。

## 卸载

```powershell
.\Uninstall-Toggle.ps1
```

这会移除计划任务、运行时目录、请求目录和当前用户的快捷方式，但**不会**改变设备当前绑定的驱动。需要手动恢复时按仓库根目录 `BINDING.md` 操作。

## 日志与故障排查

- 助手日志：`%ProgramData%\MoonRiver3Switch\switch.log`
- 请求/状态：`%PUBLIC%\MoonRiver3Switch\request.txt`、`status.txt`
- 提示超时：确认计划任务 `MoonRiver3SwitchHelper` 正在运行。
- 提示找不到 libusbK INF：先用 Zadig 给设备绑定过一次 libusbK，或用 `-AsioInf` 重新安装。
- 提示找不到 DevCon：把 `devcon.exe` 放到脚本目录、放进 PATH，或用 `-DevconPath` 重新安装。
