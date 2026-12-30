# MOONRIVER 3 ASIO

[English](README.md)

面向 **MOONDROP MOONRIVER 3**（USB `VID 35D8 / PID 43DA`）的 Windows x64 原生 DSD / PCM ASIO 2.3 驱动。

本项目是 [B5-Software/moondrop-dawn-pro2-asio](https://github.com/B5-Software/moondrop-dawn-pro2-asio) 的分支，已适配水月雨 MOONRIVER 3。原项目说明保留在 `UPSTREAM_README.md`。

## 特性

- **原生 DSD64 / DSD128 / DSD256**：通过 UAC2 alternate setting 4（`RAW_DATA`、32 位子槽）直出；UAC2 时钟设为 `DSD 采样率 / 32`。
- **PCM 16 / 24 / 32-bit**，44.1–384 kHz，分别使用 alternate setting 1 / 2 / 3。
- **硬件反馈调速**：监听 USB 端点 `0x83` 的异步反馈。
- **用户态 libusbK KISO 引擎**（已验证路径）：
  - 以 ASAP 方式串联 1 ms OUT URB，并按 FIFO 批量回收；
  - 即时软件环形缓冲与直接帧打包；
  - `AVRT_PRIORITY_CRITICAL`、`timeBeginPeriod(1)`、异步日志；
  - 支持 `bufferSwitchTimeInfo` 与纳秒时间戳。
- **本分支对 libusbK 的防断流加固**：
  - 用户态默认值 `UrbRing=4`、`JitterMs=2`（内核路径保持 3 / 1）；
  - 填充 URB 前按实际所需字节数精确补水；
  - 反馈 IN 连续失败后退避重试，并对连续 OUT 错误记录/恢复。
- **可选实验性内核态后端**（`kernel/`，`mr3audio.sys`：WaveRT PCM + 内核 DPC ASIO + ASIO 优先级）。需要测试签名，默认不启用、也不是必需路径，详见 `kernel/README.md`。
- HID 接口 0 和 1 保持 Windows 默认 HID 驱动，不受影响。

**用户态 libusbK 路径是受支持并经硬件验证的路径。**

## 环境要求

- Windows 10 或 11 x64，MOONDROP MOONRIVER 3。
- 音频功能 **MI_02** 必须绑定到 **libusbK**；绑定前请先读 `BINDING.md`。
- 编译出的 ASIO DLL 同目录需要匹配的 x64 `libusbK.dll`（安装脚本会检查）。本仓库不附带该二进制；请通过 [Zadig](https://zadig.akeo.ie/) 或 libusbK 发行包安装，并把 `libusbK.dll` 复制到 `moonriver3_asio.dll` 旁边。
- 编译环境：Visual Studio Build Tools（MSVC x64）**或** MinGW-w64 g++ 8.1+。

## 编译

```bat
build_asio.bat
```

脚本优先使用 MinGW，否则通过 `vswhere` 查找 MSVC。MSVC 使用 `/MT` 静态运行库，不需要 VC 运行库 DLL。手动编译命令见脚本及提交历史。

## 安装

1. 关闭 ASIO 宿主以及 Apple Music / AMExclusive。
2. 按 `BINDING.md` 把音频功能 **MI_02**（不是 MI_03）绑定到 **libusbK**。
3. 将 `libusbK.dll` 放到 `moonriver3_asio.dll` 同目录。
4. 以管理员身份运行 `install_asio.bat`，注册 x64 进程内 COM 服务。
5. 在支持 ASIO 2.3 的播放器中选择 **MOONDROP MOONRIVER 3 ASIO**。

`uninstall_asio.bat` 用于移除 COM 注册。要恢复正常 Windows 音频，请把 MI_02 重新绑定回 `usbaudio2`（见 `BINDING.md`）。

## 格式与 ASIO 调用

| 输出格式 | ASIO 采样率 | ASIO 声道缓冲类型 | USB 设置 |
|---|---|---|---|
| PCM 16/24/32-bit | 44100–384000 | Int16/Int24/Int32 LSB（`PcmFormat` = 16/24/32） | Alt 1 / 2 / 3 |
| DSD64 | 2822400 | `ASIOSTDSDInt8MSB1`（33） | Alt 4，时钟 88200 |
| DSD128 | 5644800 | `ASIOSTDSDInt8MSB1`（33） | Alt 4，时钟 176400 |
| DSD256 | 11289600 | `ASIOSTDSDInt8MSB1`（33） | Alt 4，时钟 352800 |

原生 DSD 宿主需要：

1. 用 `setSampleRate()` 设置 `2822400`、`5644800` 或 `11289600`。
2. 可选地调用 `future(kAsioSetIoFormat, ...)` 并将格式设为 `kASIODSDFormat`；驱动也会根据 DSD 采样率自动进入 DSD 模式。
3. 用 `getBufferSize()` 返回的尺寸创建两个输出缓冲；DSD 下尺寸单位是 **DSD bit**，必须是 32 的倍数（实测可用 8192 / 16384 / 32768），`preferred` 约 2 ms。
4. 每个声道的缓冲按 **MSB-first** 填 8 个 DSD bit/字节。DSF 文件是 LSB-first 存储；除非开启 `DsdRev` 注册表项，否则发送前需要逐字节位反转。
5. 调用 `start()`。`getChannelInfo()` 返回 `ASIOSTDSDInt8MSB1`。

`getLatencies()` 返回的是软件估算值（ASIO 缓冲 + 环形/USB 流水线），不是物理回环实测延迟。

## 诊断与调参

在 `HKCU\Software\MOONDROP MOONRIVER 3 ASIO` 下设置 DWORD `EnableLog=1`，驱动会在 `%TEMP%\moonriver3_asio.log` 写日志（4 MiB 轮转）。常用参数：

| 参数 | 默认值 | 含义 |
|---|---|---|
| `PcmFormat` | 32 | PCM 位深 16 / 24 / 32（Alt 1/2/3） |
| `UrbRing` | 4（libusbK），3（内核） | 在途的 1 ms URB 数量 |
| `JitterMs` | 2（libusbK），1（内核） | 额外软件环余量（毫秒） |
| `UrbPackets` | 8 | 每个 URB 的包数 |
| `DsdRev` | 0 | 按位反转 DSD 字节（适配 LSB-first 源） |
| `DsdSwap` | 0 | DSD 模式下交换左右声道 |
| `PcmSwap` | 0 | PCM 模式下交换左右声道 |

`BINDING.md` 中有绑定方法、PCM（usbaudio2）与 ASIO（libusbK）之间的切换、故障排查以及引擎细节。

## ASIO / PCM 一键切换

可选的 [switch](switch/README.md) 目录提供可移植的一键切换脚本（SYSTEM 助手任务）：读取设备当前服务名，在 `libusbK`（ASIO）与 `usbaudio2`（PCM）之间切换。除切换开关外，还会创建直接指定 ASIO / PCM 的快捷方式。如果安装了 EX_AM_Exclusive，助手还会把它的 `output_device` 同步为当前模式（ASIO 驱动或对应的 WASAPI 端点），并分别记住两种模式最后一次有效的选择。路径取自当前用户桌面、`%ProgramData%` 和 `%PUBLIC%`；硬件 ID、服务名、libusbK INF 和 DevCon 路径均可配置。仓库不附带 libusbK 二进制或 DevCon。

## 验证说明

在 Windows 11 x64 上使用 libusbK 用户态路径的开发测试中，PCM 48 kHz/32-bit 以及原生 DSD64、DSD128、DSD256 均记录到 `glitches=0`、`underruns=0`。实际表现取决于宿主、USB 控制器、电源管理和缓冲设置，请在自己的硬件上验证。

## 许可与致谢

MIT，详见 [`LICENSE`](LICENSE)、[`ACKNOWLEDGEMENTS.md`](ACKNOWLEDGEMENTS.md) 和 [`UPSTREAM_README.md`](UPSTREAM_README.md)。

本项目基于 [B5-Software/moondrop-dawn-pro2-asio](https://github.com/B5-Software/moondrop-dawn-pro2-asio) 修改而来，原项目由 B5-Software 创建。感谢原项目作者与所有贡献者提供的驱动架构、ASIO 实现和 libusbK 传输基础。本分支完成了 MOONRIVER 3 的硬件适配、问题修复、libusbK 引擎加固、可选内核态后端以及可移植的一键切换脚本。ASIO 是 Steinberg Media Technologies GmbH 的商标；ASIO SDK 头文件仍适用其原始条款。
