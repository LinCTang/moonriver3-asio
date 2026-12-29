# Acknowledgements / 鸣谢

## Original project

This repository is a fork of **[B5-Software/moondrop-dawn-pro2-asio](https://github.com/B5-Software/moondrop-dawn-pro2-asio)**, an open-source native DSD ASIO driver for the MOONDROP DAWN PRO 2, created by **B5-Software** ([@B5-Software](https://github.com/B5-Software)) and released under the **MIT License**.

The original driver design, ASIO interface implementation, native DSD/PCM user-mode libusbK transport, hardware-feedback pacing and much of the technical groundwork come from that project. The upstream README is preserved verbatim as [`UPSTREAM_README.md`](UPSTREAM_README.md), and the upstream MIT copyright notice is retained in [`LICENSE`](LICENSE).

Thank you to B5-Software and all contributors to the upstream project.

本项目基于 **[B5-Software/moondrop-dawn-pro2-asio](https://github.com/B5-Software/moondrop-dawn-pro2-asio)** 开源项目修改而来。原项目由 **B5-Software** 创建并以 **MIT License** 发布，其驱动架构、ASIO 接口实现、原生 DSD/PCM 的 libusbK 用户态传输、硬件反馈同步等技术基础均来自原项目。原项目 README 完整保留在 [`UPSTREAM_README.md`](UPSTREAM_README.md)，MIT 版权声明保留在 [`LICENSE`](LICENSE)。感谢 B5-Software 及所有上游贡献者。

## MOONRIVER 3 fork

This fork adapts the driver to **MOONDROP MOONRIVER 3** (`VID 35D8 / PID 43DA`) and is maintained by **LinCTang**. Fork changes include:

- MOONRIVER 3 hardware identity, clock and alternate-setting handling;
- native DSD64/DSD128/DSD256 and PCM fixes on the libusbK KISO path;
- libusbK dropout/jitter hardening (URB ring, ring top-up, feedback retry, error diagnostics);
- an optional experimental kernel-mode backend (`kernel/mr3audio.sys`);
- the portable ASIO/PCM mode switcher under [`switch/`](switch/README.md);
- documentation and hardware verification notes.

本分支由 **LinCTang** 维护，在 MOONRIVER 3（`VID 35D8 / PID 43DA`）上完成硬件适配、原生 DSD/PCM 修复、libusbK 引擎防断流加固、可选的内核态实验后端、可移植的一键切换脚本以及相关文档。

## Third-party components and trademarks

- **Steinberg ASIO SDK / ASIO interface headers** — `asio.h`, `asiosys.h` and `iasiodrv.h` originate from the Steinberg ASIO SDK and remain under their original terms. ASIO is a trademark of Steinberg Media Technologies GmbH. This project is not affiliated with or endorsed by Steinberg.
- **libusbK** — the user-mode libusbK KISO transport is used for the tested driver path. libusbK is a separate project by its respective authors; the libusbK driver package and `libusbK.dll` are not bundled in this repository.
- **Microsoft DevCon / WDK** — the optional mode switcher can use Microsoft DevCon from the Windows Driver Kit. `devcon.exe` is not bundled; its use is subject to Microsoft's license terms.
- **Windows Driver Frameworks** — the optional kernel-mode backend uses Microsoft WDF/KMDF and WDK headers.
- **MOONDROP** is a trademark of its respective owner. This is an independent community project and is not affiliated with, endorsed by, or associated with MOONDROP or Cirrus Logic.

If you believe an attribution is missing or incorrect, please open an issue in this repository.
