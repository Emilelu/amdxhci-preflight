# AMDXHCIPreflight

[简体中文](README.md) | English

An OpenCore preflight kext for the AMD hackintosh **xHCI boot hang** (spinning cursor, frozen progress bar, black screen after `IOConsoleUsers`).

It runs **before** `AppleUSBXHCIPCI` binds the controller, puts the xHC back into a deterministic state after firmware/BIOS left it dirty, then deliberately withdraws and hands the controller to Apple's driver.

- Target controller: AMD Renoir / Lucienne / Cezanne xHCI `1022:1639`
- Current version: **3.1.1**
- Owns no USB services, registers no service, touches no ACPI, needs no SSDT to disable a controller
- Depends only on `com.apple.kpi.*` and `com.apple.iokit.IOPCIFamily` (2.6); inherits from `IOService`, not from any USB class

## What it does

1. **Classify**: unusable BAR0, registers reading back all-ones/all-zeros, out-of-range ports/slots → phantom controller, exits with **zero writes**.
2. **Minimal profile (default)**: put PCI function in D0 and enable memory decoding → LEGSUP hand-off (mask SMI, set `OS_OWNED`, wait for `BIOS_OWNED` clear) → wait for CNR clear → clear `USBCMD.RS` and wait for `HCH` → clear stale `PORTSC.WRC`.
3. **Full profile (`-amdxhci_full` or individual switches)**: additionally HCRST, zero CRCR/DCBAAP/CONFIG, port change bits / RxDetect, disable MSI/MSI-X; optional FLR (`-amdxhci_flr`).
4. **Withdraw**: `start()` always returns `false`, so IOKit immediately starts the next candidate, `AppleUSBXHCIPCI`.

Every step has its own timeout; a timeout only sets a flag and stops further risky writes instead of hanging the boot.

## Quick start

```bash
# macOS with Command Line Tools: host tests + both kexts, output in out/
./build-all.sh

# or use the prebuilt package in the repository
#   dist/Kexts/AMDXHCIPreflight.kext
```

1. Copy `AMDXHCIPreflight.kext` to `EFI/OC/Kexts/`.
2. Add a `Kernel → Add` entry (`MinKernel 19.0.0`, empty `MaxKernel`), see [Install](docs/en/INSTALL.md).
3. Remove or disable `GUX-RyzenXHCIFix` / `GenericUSBXHCI`.
4. Reboot. For the first boot add `-amdxhci_dryrun` to verify the chain with zero writes.

## Documentation

| English | 中文 | Contents |
|---|---|---|
| [Install](docs/en/INSTALL.md) | [安装](docs/zh-CN/INSTALL.md) | OpenCore setup, first dry run, verification, rollback, legacy GUX patch path |
| [How it works](docs/en/HOW-IT-WORKS.md) | [工作原理](docs/zh-CN/HOW-IT-WORKS.md) | Root cause, GUX fork analysis, preflight stages, the two profiles, safety design |
| [Boot args & report](docs/en/BOOT-ARGS.md) | [开关与报告](docs/zh-CN/BOOT-ARGS.md) | All boot args, report line, flags, ioreg properties, NVRAM |
| [Building & testing](docs/en/BUILDING.md) | [构建与测试](docs/zh-CN/BUILDING.md) | Unit tests, syntax check, kext build, GUX patch generator, CI |
| [Compatibility & limits](docs/en/COMPATIBILITY.md) | [兼容性与边界](docs/zh-CN/COMPATIBILITY.md) | Support matrix, hardware evidence, known limitations |
| [Changelog](docs/en/CHANGELOG.md) | [版本历史](docs/zh-CN/CHANGELOG.md) | 1.0.0 → 3.1.1 |

## Status

- **3.1.1** (2026-12-20) is current: on top of the 3.1.0 safety hardening it drops bus mastering before quiesce and adds `-amdxhci_noforcehandoff`.
- Hardware record: Lenovo Legion R7000 2020 (Renoir `1022:1639`) on macOS 26.7.3 (25G342), 3.1.0 loaded and ran (`amdxhci-ran = Yes`, `status = 0`) with GUX not loaded; one auto-reset was still observed on the first boot (n=1, not fully fixed).
- 3.1.1 was built and deployed to that machine's EFI. Older macOS versions (Catalina–Sequoia) have dependency/binary compatibility checks only, no hardware run record. See [Compatibility & limits](docs/en/COMPATIBILITY.md).

## Repository layout

```
core/AMDXHCIPreflight.h     header-only preflight core (no IOKit, host-testable)
core/test_amdxhci.cpp       simulated AMD xHC unit tests (22 scenarios / 139 checks)
kext/                       standalone kext: IOService subclass, runs preflight, then withdraws
gux/                        GUX-RyzenXHCIFix patch path (older macOS; GUX cannot load on macOS 26)
dist/                       prebuilt OpenCore package + Kernel → Add snippet
docs/                       Chinese / English documentation
build-all.sh                one-shot tests + kext + GUX kext build
```

## Credits

- Root-cause analysis follows Linux `drivers/usb/host/pci-quirks.c` and the xHCI 1.0/1.1 specification
- The GUX patch path is based on [RattletraPM/GUX-RyzenXHCIFix](https://github.com/RattletraPM/GUX-RyzenXHCIFix) (Zenith432's GenericUSBXHCI)
- Compatibility findings come from hardware runs on macOS 26.7.3 and checks of Apple kernel symbols
