# Changelog

## 3.1.1 — 2026-12-20

- **No bus mastering before quiesce**: `pf_pci_prepare()` enables memory decoding only; bus mastering is left to `AppleUSBXHCIPCI`, so firmware rings are not touched by DMA before the controller is quiesced.
- **New `-amdxhci_noforcehandoff`**: on `BIOS_OWNED` timeout, set `kFlagHandoffTimeout` and return without force-clearing the semaphore.
- Version 3.1.1 (`core/AMDXHCIPreflight.h`, `kext/Info.plist`); unit test and documentation added.

## 3.1.0 — 2026-12-11

Reset/cleanup safety hardening (Round21+Round22):

- Dropped the pre-reset CRCR clear and the retry of an unknown reset state; re-check HCH / RS / HCRST / CNR before and after reset and before cleanup; clear stale success flags.
- Port `PORTSC.WRC` cleanup (`-amdxhci_nowrc` / `-amdxhci_wrc`, default on); new `kFlagHaltTimeout`, `kFlagUnsafeState`.
- **NVRAM report is now off by default**, opt-in with `-amdxhci_nvram_report`; balanced caller references.
- Version 3.1.0.

## 3.0.0 — 2026-12-07

- The report is also written to NVRAM (`amdxhci-result`), surviving a reboot.
- First version committed to git (v2 existed only as files): bounded preflight, classifier, BIOS hand-off, legacy SMI clear, halt, HCRST, CRCR/DCBAAP/CONFIG guard, port change bits, MSI/MSI-X disable; kext matches only `1022:1639`, supports minimal/full, dry run and boot-arg switches, and `start()` returns false to withdraw.
- Version 3.0.0.

## 2.0.0 — never committed separately

- Minimal profile becomes the default (handoff + CNR + halt + WRC cleanup); reset / ports / msi become opt-in via `-amdxhci_full` or individual switches.
- Default `d0_ms` 120 (minimal) / 10 (full).

## 1.0.0 — 2026-11-12 / 11-13

- Initial commit: header-only preflight core, GUX patch, standalone kext, CI.
- Corrected LEGSUP offsets (`cap+0` = USBLEGSUP, `cap+4` = USBLEGCTLSTS) and switched `USBLEGCTLSTS` writes to Linux's preserve mask `0x000E1FEE`.
- Added `-amdxhci_dryrun`, `-amdxhci_anyvendor`, `-amdxhci_flr` / `-amdxhci_noflr`, `amdxhci_flr_ms`.
- Lowered the `IOPCIFamily` requirement to 2.6 and `MinKernel` to 19.0.0 (Catalina+); added the Catalina..Tahoe compatibility evidence table (inferred, not measured).
- `dist/` OpenCore package, `build-all.sh`, `gux/build_gux.sh`.
