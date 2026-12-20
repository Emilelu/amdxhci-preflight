# AMDXHCIPreflight

简体中文 | [English](README.en.md)

针对 AMD 平台黑苹果 **xHCI 开机卡死**（光标卡住、进度条不动、`IOConsoleUsers` 之后黑屏）的 OpenCore preflight kext。

它在 `AppleUSBXHCIPCI` 绑定控制器**之前**运行，把固件/BIOS 留下的 xHC 状态整理成确定初态，然后主动退出，把控制器交还给 Apple 驱动。

- 目标控制器：AMD Renoir / Lucienne / Cezanne xHCI `1022:1639`
- 当前版本：**3.1.1**
- 不接管 USB、不注册服务、不改 ACPI，不需要 SSDT 禁用控制器
- 只依赖 `com.apple.kpi.*` 与 `com.apple.iopcifamily`（2.6），不继承任何 USB 类

## 它做什么

1. **分类**：BAR0 不可用、寄存器读回全 1/全 0、端口/slots 越界 → 判为幻影控制器，**零写入**退出。
2. **最小 profile（默认）**：PCI 置 D0 并开启 memory decoding → LEGSUP 交权（屏蔽 SMI、置 `OS_OWNED`、等 `BIOS_OWNED` 清零）→ 等 CNR 清零 → 清 `USBCMD.RS` 并等 `HCH` → 清残留 `PORTSC.WRC`。
3. **完整 profile（`-amdxhci_full` 或单项开关）**：额外执行 HCRST、清 CRCR/DCBAAP/CONFIG、端口 change bits / RxDetect、关闭 MSI/MSI-X；可选 FLR（`-amdxhci_flr`）。
4. **让位**：`start()` 总是返回 `false`，IOKit 立即启动下一个候选者 `AppleUSBXHCIPCI`。

每一步都有独立超时；超时只置 flag 并停止后续危险写入，不会把开机挂死。

## 快速开始

```bash
# macOS（需要 Command Line Tools）：单测 + 两个 kext，产物在 out/
./build-all.sh

# 或者直接用仓库里的预编译包
#   dist/Kexts/AMDXHCIPreflight.kext
```

1. 把 `AMDXHCIPreflight.kext` 放到 `EFI/OC/Kexts/`。
2. 在 `config.plist` 的 `Kernel → Add` 加入条目（`MinKernel 19.0.0`，`MaxKernel` 留空），见 [安装指南](docs/zh-CN/INSTALL.md)。
3. 删除或禁用 `GUX-RyzenXHCIFix` / `GenericUSBXHCI`。
4. 重启。首次建议加 `-amdxhci_dryrun` 验证链路（零写入）。

## 文档

| 中文 | English | 内容 |
|---|---|---|
| [安装](docs/zh-CN/INSTALL.md) | [Install](docs/en/INSTALL.md) | OpenCore 配置、首次干跑、验证、回滚、旧 GUX 补丁路径 |
| [工作原理](docs/zh-CN/HOW-IT-WORKS.md) | [How it works](docs/en/HOW-IT-WORKS.md) | 根因、GUX fork 分析、preflight 阶段、两档 profile、安全设计 |
| [开关与报告](docs/zh-CN/BOOT-ARGS.md) | [Boot args & report](docs/en/BOOT-ARGS.md) | 全部 boot-arg、报告行格式、flags、ioreg 属性、NVRAM |
| [构建与测试](docs/zh-CN/BUILDING.md) | [Building & testing](docs/en/BUILDING.md) | 单测、语法检查、kext 构建、GUX 补丁生成、CI |
| [兼容性与边界](docs/zh-CN/COMPATIBILITY.md) | [Compatibility & limits](docs/en/COMPATIBILITY.md) | 支持范围、实测证据、已知限制 |
| [版本历史](docs/zh-CN/CHANGELOG.md) | [Changelog](docs/en/CHANGELOG.md) | 1.0.0 → 3.1.1 |

## 状态

- **3.1.1**（2026-12-20）是当前版本：在 3.1.0 的安全加固之上，去掉 quiesce 前的 bus mastering，新增 `-amdxhci_noforcehandoff`。
- 真机记录：Lenovo Legion R7000 2020（Renoir `1022:1639`）在 macOS 26.7.3（25G342）上，3.1.0 成功加载并运行（`amdxhci-ran = Yes`，`status = 0`），GUX 未加载；首次启动仍观察到一次自动复位（n=1，未完全解决）。
- 3.1.1 已构建并部署到该机 EFI；更早的 macOS（Catalina–Sequoia）只有依赖/二进制层面的兼容性检查，没有真机运行记录。详见 [兼容性与边界](docs/zh-CN/COMPATIBILITY.md)。

## 仓库结构

```
core/AMDXHCIPreflight.h      header-only preflight 核心（无 IOKit 依赖，可宿主侧单测）
core/test_amdxhci.cpp        模拟 AMD xHC 的单元测试（22 场景 / 139 checks）
kext/                        独立 kext：IOService 子类，probe 后跑 preflight 并让位
gux/                         GUX-RyzenXHCIFix 补丁路径（旧 macOS；macOS 26 上 GUX 无法加载）
dist/                        预编译 OpenCore 包 + Kernel → Add 片段
docs/                        中文 / English 文档
build-all.sh                 单测 + kext + GUX kext 一键构建
```

## 致谢

- 根因分析参考 Linux `drivers/usb/host/pci-quirks.c` 与 xHCI 1.0/1.1 规范
- GUX 补丁路径基于 [RattletraPM/GUX-RyzenXHCIFix](https://github.com/RattletraPM/GUX-RyzenXHCIFix)（Zenith432 的 GenericUSBXHCI）
- 兼容性结论来自 macOS 26.7.3 上的实测与对 Apple 内核符号的检查
