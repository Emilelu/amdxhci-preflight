# 开关与报告

所有开关都在 `boot-args` 里；kext 的 `pf_options()` 解析它们。没有对应开关的选项只能用默认值。

## 1. Profile 与默认值

| 选项 | 最小 profile（默认） | 完整 profile（`-amdxhci_full`） |
|---|---|---|
| `halt`（清 RS 等 HCH） | on | on |
| `handoff`（LEGSUP 交权） | on | on |
| `portsc_wrc`（清残留 WRC） | on | on |
| `reset`（HCRST + 清 ring） | off | on |
| `ports`（change bits / RxDetect） | off | on |
| `msi`（关 MSI/MSI-X） | off | on |
| `flr`（PCIe FLR） | off | off |
| `no_force_handoff` | off | off |
| `cnr_ms` | 5000 | 1200 |
| `halt_ms` | 100 | 250 |
| `reset_ms` | 1000 | 1000 |
| `handoff_ms` | 1000 | 1000 |
| `flr_ms` | 200 | 200 |
| `d0_ms` | 120 | 10 |
| `log_level` | 1 | 1 |

`reset_retries` 和 `max_total_ms` 仍在 `Options` 里，但当前代码不使用：reset 只尝试一次，任何超时都不会重试；每次等待由各自超时限制，没有全局上限。

## 2. boot-arg 列表

### 总开关与 profile

| boot-arg | 作用 |
|---|---|
| `-amdxhci_off` | 完全跳过 preflight（kext 仍加载并让位，属性为 `disabled by boot-arg`） |
| `-amdxhci_full` | 使用完整 profile（等价于打开 `reset` + `ports` + `msi` 及对应默认超时） |
| `-amdxhci_dryrun` | 只分类、只报告：零 MMIO 写、零 PCI 配置写、不写 NVRAM |
| `-amdxhci_nvram_report` | 额外把结果写入 NVRAM 变量 `amdxhci-result`（默认关） |

### 阶段开关

| boot-arg | 作用 |
|---|---|
| `-amdxhci_reset` / `-amdxhci_noreset` | 开 / 关 HCRST（关 HCRST 同时不执行清 ring） |
| `-amdxhci_ports` / `-amdxhci_noports` | 开 / 关端口 change bits 与 RxDetect 清理 |
| `-amdxhci_msi` / `-amdxhci_nomsi` | 开 / 关 MSI/MSI-X 使能位清理 |
| `-amdxhci_nohalt` | 不做 halt（清 RS 等 HCH） |
| `-amdxhci_nohandoff` | 不做 LEGSUP 交权 |
| `-amdxhci_nowrc` / `-amdxhci_wrc` | 关 / 开残留 `PORTSC.WRC` 清理（默认开） |
| `-amdxhci_rxdetect_all` | 所有端口一律强制回 RxDetect，不只卡住的端口 |
| `-amdxhci_noforcehandoff` | `BIOS_OWNED` 超时后不强行清信号量，只置 `kFlagHandoffTimeout` 并返回 |
| `-amdxhci_flr` / `-amdxhci_noflr` | 开 / 关 PCIe Function Level Reset（默认关） |

### 超时与数值

| boot-arg | 默认 | 说明 |
|---|---|---|
| `amdxhci_cnr_ms=N` | 5000（最小）/ 1200（完整） | 等 `USBSTS.CNR` 清零 |
| `amdxhci_handoff_ms=N` | 1000 | 等 `BIOS_OWNED` 清零 |
| `amdxhci_reset_ms=N` | 1000 | 等 `HCRST` 自清 |
| `amdxhci_flr_ms=N` | 200 | 等 FLR 完成 |
| `amdxhci_d0_ms=N` | 120（最小）/ 10（完整） | D3→D0 后的 settle 延迟，上限 5000 |
| `amdxhci_retries=N` | — | 兼容保留，当前不生效（reset 不重试） |
| `amdxhci_log=N` | 1 | `0` 抑制核心报告行；`>=1` 输出报告行。当前没有逐阶段 verbose 日志；kext 自己始终输出一行带版本号的报告 |

`halt_ms` 没有 boot-arg，只有 profile 默认值（100 / 250）。

### 测试用（非 AMD 机器验证链路）

| boot-arg | 作用 |
|---|---|
| `-amdxhci_anyvendor` | 允许 `probe()` 匹配非 `0x1022` 的 vendor |
| `-amdxhci_anydev` | 允许 `probe()` 匹配非 `0x1639` 的 device |

没有 `dryrun` 时 `start()` 仍会拒绝在非 AMD 控制器上真正执行。两者只用于配合 `-amdxhci_dryrun` 验证「入口点 → 类注册 → personality → start → 报告」链路。

## 3. 报告行

格式：

```
<status> <vendor>:<device> cap=<CapLength> ver=<HCIVersion> ports=<N> slots=<N> mode=min|full
  [legs=<XECP offset>] ho=<ok|forced|fail|none> [flr=ok|fail] [wrc=<N>]
  rst=<skip|ok/<N>ms|fail> rx=<skip|mask> [rxhi=<mask>] msi=<skip|N> t=<ms> flags=0x<hex>
```

- `status`：`ok`（0）、`warn`（1）、`bailed`（2）。
- `mode=min` 时 `rst=skip rx=skip msi=skip`，不输出 `rxhi`。
- `ho`：`forced`（超时后强制清 `BIOS_OWNED`）、`fail`（交权超时，通常是加了 `-amdxhci_noforcehandoff`）、`none`（没有 LEGSUP 能力）、`ok`。
- `flr` 只在 FLR 成功或超时时出现；`wrc` 只在清理过 WRC 时出现。
- `msi`：1 = 关了 MSI，2 = 关了 MSI-X，3 = 两者都关。
- 示例（最小 profile）：`ok 0x1022:0x1639 cap=0x40 ver=0x0110 ports=6 slots=64 mode=min legs=0x110 ho=ok wrc=1 rst=skip rx=skip msi=skip t=12 flags=0x00100080`
- 示例（完整 profile）：`ok 0x1022:0x1639 cap=0x40 ver=0x0110 ports=6 slots=64 mode=full legs=0x110 ho=ok rst=ok/20ms rx=0x00000024 rxhi=0x0 msi=3 t=20 flags=0x00003d80`

## 4. flags 位

| 位 | 名称 | 含义 |
|---|---|---|
| `0x000001` | `kFlagPhantom` | 判为幻影控制器，未做任何写入 |
| `0x000002` | `kFlagBailSafe` | 分类失败，走了保守路径（未写入） |
| `0x000004` | `kFlagRegFault` | MMIO 读回全 1/全 0，寄存器不可达 |
| `0x000008` | `kFlagCnrTimeout` | CNR 在超时内没清 |
| `0x000010` | `kFlagLegacyMissing` | 扩展能力链里没有 LEGSUP |
| `0x000020` | `kFlagHandoffForced` | BIOS 不放手，强制夺权（正常表现） |
| `0x000040` | `kFlagHandoffTimeout` | 交权超时（`-amdxhci_noforcehandoff` 时出现） |
| `0x000080` | `kFlagHalted` | 控制器已停（观察到 HCH） |
| `0x000100` | `kFlagResetOk` | HCRST 成功 |
| `0x000200` | `kFlagResetTimeout` | HCRST 未在超时内自清 |
| `0x000400` | `kFlagRingsZeroed` | CRCR/DCBAAP/CONFIG 已清零 |
| `0x000800` | `kFlagPortsCleared` | 端口 change bits 已清 |
| `0x001000` | `kFlagRxDetectForced` | 有端口被强制拉回 RxDetect |
| `0x002000` | `kFlagMsiOff` | MSI/MSI-X 使能位已关 |
| `0x004000` | `kFlagSkew` | 端口循环遇到寄存器错误 |
| `0x008000` | `kFlagDryRun` | 干跑：按设计零写入 |
| `0x010000` | `kFlagFlrOk` | PCIe FLR 完成 |
| `0x020000` | `kFlagFlrSkipped` | 没有 PCIe 能力或不支持 FLR |
| `0x040000` | `kFlagFlrTimeout` | FLR 未在超时内完成 |
| `0x080000` | `kFlagMinimal` | 已定义，当前代码未使用 |
| `0x100000` | `kFlagWrcFixed` | 清理了残留的 `PORTSC.WRC` |
| `0x200000` | `kFlagHaltTimeout` | 等 HCH 超时 |
| `0x400000` | `kFlagUnsafeState` | 实时状态不满足安全前提（如在途 reset），停止后续操作 |

`status` 为 `warn` 的条件：`kFlagCnrTimeout`、`kFlagResetTimeout`、`kFlagHandoffTimeout`、`kFlagRegFault`、`kFlagSkew`、`kFlagFlrTimeout`、`kFlagHaltTimeout`、`kFlagUnsafeState` 任意一个置位。`kFlagHandoffForced` 不算错误。

## 5. ioreg 属性与 NVRAM

控制器（`IOPCIDevice`）上的属性：

| 属性 | 内容 |
|---|---|
| `amdxhci-ran` | `true`：`start()` 已走到让位逻辑 |
| `amdxhci-preflight-enabled` | `true`：`pf_run()` 已开始 |
| `amdxhci-version` | `3.1.1` |
| `amdxhci-mode` | `min` 或 `full` |
| `amdxhci-pm` | `d0` / `d3hot->d0` / `d2->d0` / `d1->d0` / `no-pm-cap` / `dryrun` |
| `amdxhci-d0-ms` | 本次使用的 D0 settle 延迟（非 dryrun） |
| `amdxhci-preflight` | 报告行；或 `no BAR0 mapping` / `skipped: not an AMD controller` / `disabled by boot-arg` |
| `amdxhci-status` / `-flags` / `-ports` / `-legacy-cap` / `-reset-attempts` / `-total-ms` / `-bar-bytes` / `-hci-version` | 报告字段的数值形式 |
| `amdxhci-dryrun` | `true`：本次是干跑 |
| `amdxhci-flr` | `disabled` / `ok` / `timeout` / `not-supported` |
| `amdxhci-phantom` | `true`：判为幻影控制器 |

NVRAM：只有加 `-amdxhci_nvram_report` 且不是 dryrun 时写入 `amdxhci-result`，格式 `<report line>|st=<status>|fl=0x<flags>`，例如：

```
v3.1.1 ok 0x1022:0x1639 cap=0x40 ver=0x0110 ports=6 slots=64 mode=min legs=0x110 ho=ok wrc=1 rst=skip rx=skip msi=skip t=12 flags=0x00100080|st=0|fl=0x100080
```

## 6. 验证命令

```bash
kmutil showloaded --list-only | grep -i amdxhci
ioreg -rc IOPCIDevice -l | grep -E 'amdxhci-(preflight|status|flags|mode|ran|version)'
log show --last boot --predicate 'eventMessage CONTAINS "AMDXHCIPreflight"' --info | tail -10
nvram -p | grep amdxhci          # 仅 -amdxhci_nvram_report
```
