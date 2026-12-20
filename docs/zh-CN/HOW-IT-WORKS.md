# 工作原理

## 1. 问题

AMD 主板的 UEFI 在 `ExitBootServices` 之后经常没有把 xHC 干净地交给 OS。Apple 的 `AppleUSBXHCIPCI` 假定自己从一个静止的控制器启动，它不检查也不处理 `USBLEGSUP`。固件遗留状态一旦踩中下面任意一条，驱动就会在启动早期长时间自旋（光标卡住、进度条不动、`IOConsoleUsers` 之后黑屏）：

| # | 遗留状态 | 后果 |
|---|---|---|
| 1 | `USBLEGSUP.BIOS_OWNED` 仍置位，USB SMI 使能位还开着 | BIOS 的 SMI 继续插手端口状态，HCRST / port reset 被反复打断 |
| 2 | `USBSTS.CNR`（Controller Not Ready）未清 | HCRST 无效，驱动死等 |
| 3 | 端口停在 Polling / Recovery / HotReset / Compliance | port reset 超时 |
| 4 | 固件遗留的 `CRCR` / `DCBAAP` 指向已不属于 OS 的内存 | 控制器可能 DMA 到旧 ring |
| 5 | 固件使能了 MSI/MSI-X 但中断未路由 | 等一个永远不来的中断 |
| 6 | 控制器处于 D3 或未开 memory decoding | 碰 MMIO 本身就是错的 |

Intel 机器的 UEFI 通常会把 xHC 干净交接（`USBLEGSUP` 交权、SMI 关掉、端口回 RxDetect），所以问题集中在 AMD 平台，且卡的位置取决于固件留下了哪一种脏状态。

## 2. GUX-RyzenXHCIFix 的「修复」只是副作用

上游 [GUX-RyzenXHCIFix](https://github.com/RattletraPM/GUX-RyzenXHCIFix) 的 commit `b7c0850` 把 `GenericUSBXHCI/V1Pure.cpp` 的 `UIMInitialize()` 里这个判断的大括号注释掉，使函数**无条件**提前退出：

```cpp
//if (!_filterInterruptSource) {
    IOLog("%s: Unable to create filterInterruptEventSource\n", __FUNCTION__);
    UIMFinalize();
    return kIOReturnNoResources;
//}
```

`start()` 失败 → IOKit 换下一个候选者 → `AppleUSBXHCIPCI` 接手。

但在退出点之前，它只做了：映射 BAR0、`SetVendorInfo()`/`GetErrataBits()`、写 PCI `Command = MemorySpace`（**写而不是或**，会顺手清掉 bus mastering）、读 `HCSParams`、`findInterruptIndex()`、创建并丢弃一个 `IOFilterInterruptEventSource`。

真正让控制器可用的步骤一个都没执行：`TakeOwnershipFromBios()`、`ResetController()`、`InitializePorts()`、清 ring / DCBAA、关闭 MSI。也就是说，Apple 驱动看到的是固件留下的任意状态；「有时能开、有时不能」取决于这次固件留下了什么、两个 xHC 谁先 probe。

> 关于偏移的更正：GUX 的 `USBLEGSUP` 偏移**没有错**。按 Linux `xhci-ext-caps.h`，`USBLEGSUP` 在结构第一个 dword（`cap+0`，与 capId/next 同字），`USBLEGCTLSTS` 在 `cap+4`；GUX 的 `Read32Reg(_pUSBLegSup)` / `Write32Reg(_pUSBLegSup+1, …)` 是对的。它错在根本没走到那段代码。

### 为什么 SSDT 禁一个控制器能缓解

AMD 平台通常有两个 xHC（CPU 侧 + 芯片组侧），两个 `IOPCIDevice` 并行 probe/start，共享 PCIe 链路和 ACPI 电源状态；禁掉一个就少一个竞争者，撞上竞态的窗口小得多。这是从现象反推的**推理**，不是抓到的 trace；本 preflight 的目标是把不确定性换成确定性动作，无论一个还是两个控制器都不再依赖时序。

## 3. macOS 26 (Tahoe) 上 GUX 路径走不通

在 macOS 26.7.3 上实测：

- `IOUSBFamily` 已改名为 `IOUSBHostFamily`，GUX 的依赖声明直接解析失败。
- 即使改掉依赖名，Tahoe 内核集合里没有导出的 `IOUSBControllerV3`，也没有它依赖的 `IOUSBControllerIsochListElement::gMetaClass`（`nm BootKernelExtensions.kc | grep -c IOUSBControllerV3` 为 0），加载时报 `Cannot find symbol for metaclass ...`。
- GUX 的实现建立在 `IOUSBControllerV3` 和 10.10 的 vtable 布局上；结构体/vtable 每版都在长，偏移对不上时写进去的就是垃圾，这也解释了 Sonoma 之后开始偶发卡死。

因此 **macOS 26 只能用独立 kext**（方案 B）。`gux/` 里的补丁路径只适用于仍能加载 GUX 的旧系统。

## 4. 独立 kext 的设计

`kext/AMDXHCIPreflight.cpp` 是 `IOService` 子类：

- `probe()` 只匹配 `vendor 0x1022` + `device 0x1639`（`Info.plist` 里 `IOPCIPrimaryMatch = 0x16391022`），`IOProbeScore = 10000`，不碰 MMIO（probe 阶段没有串行化保证）。
- 不继承 `IOUSBController`，所以 10.x 头文件编译出的 vtable 永远不会挡在新内核前面。
- `start()` 跑 preflight 后**总是 `return false`**：IOKit 会摘掉这个候选者并启动默认匹配类别里的下一个候选者 `AppleUSBXHCIPCI`。
- 不设 `IOMatchCategory`，与 `AppleUSBXHCIPCI` 同属默认匹配类别，保证「先跑 preflight，再让位」的顺序。
- 只依赖 `com.apple.kpi.iokit` / `com.apple.kpi.libkern`（12.0.0）与 `com.apple.iokit.IOPCIFamily`（2.6）。

## 5. Preflight 阶段

核心在 `core/AMDXHCIPreflight.h`：header-only、不依赖 IOKit、不做分配、无 libc；所有寄存器访问走 `amdxhci::Io` 回调表，因此同一份代码可以在宿主侧对模拟控制器跑单测。

### 5.1 分类（所有 profile）

- `BAR0 < 4K`、cap 区读回全 1/全 0、`CapLength` 不在 `0x20..0xFC`、HCI version 不在 `0x0090..0x0140`、端口数 0 或 >127、slots 为 0、端口区超出 BAR → 判为幻影控制器，置 `kFlagPhantom`，**零写入**直接退出。
- 这也覆盖了「空的 PCI 槽被类匹配到」的情况：往幻影设备写寄存器就是挂死。

### 5.2 最小 profile（默认）

`MinimalDefaults()` 打开：`handoff`、`halt`、`portsc_wrc`。其余阶段关闭。

| 顺序 | 动作 | 说明 |
|---|---|---|
| 0 | PCI 侧（kext `pf_pci_prepare`） | 只开 memory decoding（不碰 bus mastering）；若有 PM 能力且不在 D0，写 D0 后 `IOSleep(d0_ms)`（最小 profile 默认 120 ms）再确认 memory decoding |
| 1 | `do_handoff()` | 从 `HCCParams.XECP` 走扩展能力链找 capId=1；写 `cap+4` 屏蔽 SMI（保留只读位、W1C 事件位）；置 `OS_OWNED`；等 `BIOS_OWNED` 清零（`handoff_ms` 默认 1000）。超时默认强制 `(sup \| OS) & ~BIOS` 并记 `kFlagHandoffForced`；加 `-amdxhci_noforcehandoff` 则只记 `kFlagHandoffTimeout` 并返回 |
| 2 | CNR | 仅当入口 `USBSTS.CNR` 置位（或启用了 reset）时等待 CNR 清零（`cnr_ms` 默认 5000）；超时置 `kFlagCnrTimeout` 并停止后续编程 |
| 3 | `do_halt()` | 若 `USBCMD.RST` 置位 → `kFlagUnsafeState`，不写；清 `RS/INTE/HSEE/EWE`，等 `USBSTS.HCH`（`halt_ms` 默认 100）；超时置 `kFlagHaltTimeout` 并停止 |
| 4 | `do_portsc_wrc()` | 逐端口读 `PORTSC`；若 `WRC` 置位，只写回 `(psc & kPortWriteBack) \| WRC`，保留连接/使能/电源/其他 change 位；全部端口读回 0 则记 `kFlagRegFault` |

### 5.3 完整 profile（`-amdxhci_full` 或单项开关）

在最小 profile 基础上增加（`Defaults()`）：

- `cnr_ms=1200`、`halt_ms=250`、`d0_ms=10`。
- **HCRST**（`do_reset`）：要求 `USBCMD` 的 RS/RST 清零、CNR 清零、已 halt，否则 `kFlagUnsafeState`；写 `HCRST`，等自清（`reset_ms` 默认 1000），再等 CNR 清零，并再次确认状态。**只尝试一次**；超时置 `kFlagResetTimeout` 并停止，不重试未知状态。
- **清 ring**（`do_zero_rings`）：仅在 reset 成功且无超时/寄存器错误时，再次确认控制器静止后写 `CRCR=0`、`DCBAAP=0`、`CONFIG=0`。
- **端口清理**（`do_ports`）：W1C 清 `USBSTS` 的 change 位；逐端口写 `(psc & kPortWriteBack) \| change bits`；PLS 处于 Polling/Recovery/HotReset/Compliance/Loopback（或 `-amdxhci_rxdetect_all`）时，带 `LWS` 写回 RxDetect。
- **关闭 MSI/MSI-X**（`do_msi`）：走 PCI 能力链，清 MSI `MC.bit0` 与 MSI-X `MC.bit15`。
- **可选 FLR**（`-amdxhci_flr`）：在所有步骤之前对 PCIe function 做 Function Level Reset（`flr_ms` 默认 200）；没有 PCIe 能力或不支持则记 `kFlagFlrSkipped`。

> 为什么 reset / ports / msi 默认关闭：`AppleUSBXHCIPCI` 接手后自己会 reset 并重编程控制器；再做一个形状不同的 reset 只会增加风险。最小 profile 只做 Linux `pci-quirks.c:quirk_usb_handoff_xhci()` 对 Renoir 做的那些事。

### 5.4 超时与状态

- 每个等待都有独立预算（`handoff_ms`、`cnr_ms`、`halt_ms`、`reset_ms`、`flr_ms`）。**没有**全局硬上限；`max_total_ms` 字段目前只是记录值，代码里没有强制执行。
- 任何超时/寄存器错误/不安全状态都会把 `status` 置为 `warn`；只有 `kFlagHandoffForced` 不算错误（是正常表现）。
- 不安全的顺序（例如 reset 未完成就清 ring、控制器还在跑就写端口）都会被守卫拦住，置 `kFlagUnsafeState` 后停止。

## 6. 报告

每次 preflight 生成一行报告，写入 ioreg 属性、内核日志，可选写入 NVRAM。格式、flags 位定义和所有 boot-arg 见 [开关与报告](BOOT-ARGS.md)。
