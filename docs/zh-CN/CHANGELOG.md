# 版本历史

## 3.1.1 — 2026-12-20

- **quiesce 前不再打开 bus mastering**：`pf_pci_prepare()` 只开 memory decoding，bus mastering 留给 `AppleUSBXHCIPCI`，避免固件遗留的 ring 在控制器被 quiesce 前被 DMA。
- **新增 `-amdxhci_noforcehandoff`**：`BIOS_OWNED` 超时后只置 `kFlagHandoffTimeout` 并返回，不强行清信号量。
- 版本号 3.1.1（`core/AMDXHCIPreflight.h`、`kext/Info.plist`）；新增对应单元测试与文档。

## 3.1.0 — 2026-12-11

reset/清理安全加固（Round21+Round22）：

- 去掉 reset 前的 CRCR 清零和未知状态的 retry；在 reset 前后、清理前重新检查 HCH / RS / HCRST / CNR；清掉过期的成功标志。
- 端口 `PORTSC.WRC` 清理（`-amdxhci_nowrc` / `-amdxhci_wrc`，默认开）；新增 `kFlagHaltTimeout`、`kFlagUnsafeState`。
- **NVRAM 报告改为默认关闭**，需显式加 `-amdxhci_nvram_report`；修正调用方引用计数。
- 版本号 3.1.0。

## 3.0.0 — 2026-12-07

- 报告同时写入 NVRAM（`amdxhci-result`），跨重启保留 preflight 结果。
- 第一个进入 git 的版本（v2 此前只以文件形式存在）：bounded preflight、classifier、BIOS handoff、legacy SMI clear、halt、HCRST、CRCR/DCBAAP/CONFIG 守卫、端口 change bits、MSI/MSI-X 关闭；kext 只匹配 `1022:1639`，支持 minimal/full、dry-run 与 boot-arg 开关，`start()` 返回 false 让位。
- 版本号 3.0.0。

## 2.0.0 — 未单独提交

- 最小 profile 成为默认（handoff + CNR + halt + WRC 清理）；reset / ports / msi 改为 `-amdxhci_full` 或单项开关启用。
- 默认 `d0_ms` 120（最小）/ 10（完整）。

## 1.0.0 — 2026-11-12 / 11-13

- 初始提交：header-only preflight 核心、GUX 补丁、独立 kext、CI。
- 修正 LEGSUP 偏移（`cap+0` = USBLEGSUP，`cap+4` = USBLEGCTLSTS），`USBLEGCTLSTS` 改用 Linux 的保留掩码 `0x000E1FEE`。
- 新增 `-amdxhci_dryrun`、`-amdxhci_anyvendor`、`-amdxhci_flr` / `-amdxhci_noflr`、`amdxhci_flr_ms`。
- 降低 `IOPCIFamily` 依赖到 2.6、`MinKernel` 到 19.0.0（Catalina 起）；补充 Catalina..Tahoe 的兼容性证据表（推断，非实测）。
- `dist/` OpenCore 包、`build-all.sh`、`gux/build_gux.sh`。
