# 兼容性与边界

## 1. 控制器

- `Info.plist` 只做 primary match：`IOPCIPrimaryMatch = 0x16391022`（AMD Renoir / Lucienne / Cezanne xHCI）。
- `probe()` 再校验 `vendor == 0x1022`、`device == 0x1639`；`-amdxhci_anyvendor` / `-amdxhci_anydev` 只用于非 AMD 机器上配合 `-amdxhci_dryrun` 验证链路。
- 不做类匹配：类匹配会误伤 `1022:1633`（GPU root port）和机器里其他 xHCI。

## 2. macOS 版本

| 系统 | 内核 | 状态 |
|---|---|---|
| macOS 26 (Tahoe) 26.7.3 / 26.7.4 | 25.x | 26.7.3（25G342）真机实测 3.1.0 加载并运行；26.7.4（25G429）已构建 3.1.1 并部署到 EFI |
| macOS 15 (Sequoia) | 24.x | 依赖与二进制检查通过，**未真机验证** |
| macOS 14 (Sonoma) | 23.x | 同上 |
| macOS 13 (Ventura) | 22.x | 同上 |
| macOS 12 (Monterey) | 21.x | 同上 |
| macOS 11 (Big Sur) | 20.x | 同上 |
| macOS 10.15 (Catalina) | 19.x | 同上；建议 `MinKernel 19.0.0` |
| macOS 10.14 及更早 | <19 | 未验证；要试需自行下调 `MinKernel` |

依据：

- 二进制没有 `LC_BUILD_VERSION` / `LC_VERSION_MIN_MACOSX`，不存在打包时写死的最低系统。
- 只依赖 `com.apple.kpi.iokit` / `com.apple.kpi.libkern`（12.0.0，10.9 起未变）与 `com.apple.iokit.IOPCIFamily`（声明 2.6）。
- 代码只调用 `IOService` / `IOPCIDevice` / `IOMemoryMap` / `IOLog` / `IOSleep` / `PE_parse_boot_argn` / `IODTNVRAM`（仅 `-amdxhci_nvram_report`）等长期存在的 KPI。

这些是**按依赖和二进制检查推出来的范围**，不是逐版本实测结论。实际只在 macOS 26.7.3 上加载并运行过。

## 3. 真机记录

**Lenovo Legion R7000 2020（Renoir `1022:1639`），macOS 26.7.3（25G342）**

- 3.1.0 通过 OpenCore 注入成功加载：`kmutil showloaded` 可见 `com.emilelu.AMDXHCIPreflight`；`ioreg` 有 `amdxhci-version = 3.1.0`、`amdxhci-ran = Yes`、`amdxhci-status = 0`、`amdxhci-mode = full`、`amdxhci-preflight = ok 0x1022:0x1639 … ho=forced/ok rst=ok/1ms ports=6 mode=full`；`GenericUSBXHCI` 未加载。
- 首次启动在 verbose 阶段仍观察到一次自动复位，之后进入 macOS。**n=1，未完全解决**。
- 3.1.1 针对早期复位做了两处调整（quiesce 前不打开 bus mastering；新增 `-amdxhci_noforcehandoff`），已构建并部署到该机 EFI；需要更多冷启动样本确认。

**旧路径（GUX 补丁）在 macOS 26 上不可用**：`IOUSBFamily` 已改名 `IOUSBHostFamily`，且 Tahoe 内核集合没有 `IOUSBControllerV3` / `IOUSBControllerIsochListElement::gMetaClass` 符号，GUX 无法加载。详见 [工作原理](HOW-IT-WORKS.md) 第 3 节。

## 4. 已知边界

- 不处理 ACPI 的 `_PS0/_PS3` 或 `XHCI` 的 `_DSM`；Apple 驱动自己走电源管理。如果卡住发生在 `AppleUSBXHCIPCI` 接管之后（USB 设备树建完再卡），问题不在这里。
- 不使用 `DBOFF` / `RTSOFF`（GUX 里两者字节/DWORD 偏移用法不一致）；只用 `CapLength`（字节偏移）和 `HCCParams.XECP`（DWORD 偏移）。
- 如果 `flags` 带 `kFlagPhantom`（`0x1`）出现在一个确定存在的控制器上，说明 BAR0 没被正确分配（BIOS/OC 的 `ResizeAppleGpuBars`、Above4G 或 ACPI `_CRS` 问题）；preflight 选择什么都不写，先去修 ACPI/PCI 资源分配。
- 不做 `XHCI_HCC_AC64` 之外的 64 位地址能力判断，也不调整 `PageSize`；Apple 驱动会重做。
- `reset_retries` / `max_total_ms` 仍存在于 `Options`，但当前代码不使用：reset 只尝试一次，不重试未知状态；没有全局耗时上限，只有各阶段超时。
- `amdxhci_log` 当前只有 0（静默核心报告行）与 `>=1`（输出报告行）两种效果，没有逐阶段 verbose 日志。
- 端口 RxDetect 掩码只有 `rx` / `rxhi` 两个 32 位字段，覆盖端口 0–63；超过 64 端口的控制器不在设计目标内。
- 仅支持 x86_64（`Arch = x86_64`）；Apple Silicon 不适用。
- `dist/Kexts/AMDXHCIPreflight.kext` 是 3.1.1 的预编译包；重新构建后请同步更新。
