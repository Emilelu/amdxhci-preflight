# Compatibility & limits

## 1. Controller

- `Info.plist` does a primary match only: `IOPCIPrimaryMatch = 0x16391022` (AMD Renoir / Lucienne / Cezanne xHCI).
- `probe()` re-checks `vendor == 0x1022` and `device == 0x1639`; `-amdxhci_anyvendor` / `-amdxhci_anydev` exist only to verify the chain on non-AMD hardware together with `-amdxhci_dryrun`.
- No class match: a class match would also claim `1022:1633` (the GPU root port) and every other xHCI in the machine.

## 2. macOS versions

| macOS | Kernel | Status |
|---|---|---|
| macOS 26 (Tahoe) 26.7.3 / 26.7.4 | 25.x | 26.7.3 (25G342): 3.1.0 loaded and ran on hardware; 26.7.4 (25G429): 3.1.1 built and deployed to the EFI |
| macOS 15 (Sequoia) | 24.x | dependency/binary checks pass, **not run on hardware** |
| macOS 14 (Sonoma) | 23.x | same |
| macOS 13 (Ventura) | 22.x | same |
| macOS 12 (Monterey) | 21.x | same |
| macOS 11 (Big Sur) | 20.x | same |
| macOS 10.15 (Catalina) | 19.x | same; recommended `MinKernel 19.0.0` |
| macOS 10.14 and older | <19 | unverified; lower `MinKernel` yourself if you want to try |

Basis:

- The binary has no `LC_BUILD_VERSION` / `LC_VERSION_MIN_MACOSX`; nothing is baked in at build time.
- It depends only on `com.apple.kpi.iokit` / `com.apple.kpi.libkern` (12.0.0, unchanged since 10.9) and `com.apple.iokit.IOPCIFamily` (declared 2.6).
- The code calls only long-standing KPIs: `IOService`, `IOPCIDevice`, `IOMemoryMap`, `IOLog`, `IOSleep`, `PE_parse_boot_argn`, and `IODTNVRAM` (only with `-amdxhci_nvram_report`).

These are **ranges inferred from dependency and binary checks**, not per-version hardware results. It has actually been loaded and run only on macOS 26.7.3.

## 3. Hardware record

**Lenovo Legion R7000 2020 (Renoir `1022:1639`), macOS 26.7.3 (25G342)**

- 3.1.0 loaded through OpenCore injection: `kmutil showloaded` shows `com.emilelu.AMDXHCIPreflight`; `ioreg` shows `amdxhci-version = 3.1.0`, `amdxhci-ran = Yes`, `amdxhci-status = 0`, `amdxhci-mode = full`, `amdxhci-preflight = ok 0x1022:0x1639 … ho=forced/ok rst=ok/1ms ports=6 mode=full`; `GenericUSBXHCI` was not loaded.
- One auto-reset was still observed during verbose boot on the first boot, after which macOS started. **n=1, not fully fixed.**
- 3.1.1 targets that early reset with two changes (no bus mastering before quiesce; `-amdxhci_noforcehandoff`) and has been built and deployed to that machine's EFI; more cold-boot samples are needed.

**The legacy path (GUX patch) does not work on macOS 26**: `IOUSBFamily` was renamed to `IOUSBHostFamily`, and the Tahoe kernel collection has no `IOUSBControllerV3` / `IOUSBControllerIsochListElement::gMetaClass` symbols, so GUX cannot load. See [How it works](HOW-IT-WORKS.md) section 3.

## 4. Known limits

- No ACPI `_PS0/_PS3` or `XHCI` `_DSM` handling; Apple's driver runs power management itself. If the hang happens after `AppleUSBXHCIPCI` took over (USB device tree built, then hang), this is not the place.
- `DBOFF` / `RTSOFF` are not used (GUX uses them inconsistently as byte vs dword offsets); only `CapLength` (byte offset) and `HCCParams.XECP` (dword offset) are used.
- If `flags` has `kFlagPhantom` (`0x1`) on a controller that definitely exists, BAR0 was not assigned properly (BIOS/OC `ResizeAppleGpuBars`, Above4G or ACPI `_CRS`); the preflight writes nothing by design — fix ACPI/PCI resource allocation first.
- No 64-bit address capability checks beyond `XHCI_HCC_AC64`, no `PageSize` adjustment; Apple's driver redoes them.
- `reset_retries` / `max_total_ms` still exist in `Options` but are unused: reset is attempted once and an unknown state is never retried; there is no global time ceiling, only per-stage timeouts.
- `amdxhci_log` currently only distinguishes 0 (silence the core's report line) from `>=1` (log it); there is no per-stage verbose logging.
- The RxDetect mask only has `rx` / `rxhi`, covering ports 0–63; controllers with more than 64 ports are out of scope.
- x86_64 only (`Arch = x86_64`); not applicable to Apple Silicon.
- `dist/Kexts/AMDXHCIPreflight.kext` is the 3.1.1 prebuilt package; keep it in sync when rebuilding.
