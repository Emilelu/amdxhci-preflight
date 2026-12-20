# Boot args & report

All switches live in `boot-args` and are parsed by the kext's `pf_options()`. Options without a switch keep their defaults.

## 1. Profiles and defaults

| Option | Minimal profile (default) | Full profile (`-amdxhci_full`) |
|---|---|---|
| `halt` (clear RS, wait HCH) | on | on |
| `handoff` (LEGSUP hand-off) | on | on |
| `portsc_wrc` (clear stale WRC) | on | on |
| `reset` (HCRST + zero rings) | off | on |
| `ports` (change bits / RxDetect) | off | on |
| `msi` (disable MSI/MSI-X) | off | on |
| `flr` (PCIe FLR) | off | off |
| `no_force_handoff` | off | off |
| `cnr_ms` | 5000 | 1200 |
| `halt_ms` | 100 | 250 |
| `reset_ms` | 1000 | 1000 |
| `handoff_ms` | 1000 | 1000 |
| `flr_ms` | 200 | 200 |
| `d0_ms` | 120 | 10 |
| `log_level` | 1 | 1 |

`reset_retries` and `max_total_ms` still exist in `Options` but are unused by the current code: reset is attempted once and never retried after a timeout, and each wait is bounded by its own timeout with no global ceiling.

## 2. Boot args

### Master switches and profile

| boot-arg | Effect |
|---|---|
| `-amdxhci_off` | Skip the preflight entirely (kext still loads and withdraws; property is `disabled by boot-arg`) |
| `-amdxhci_full` | Use the full profile (turns on `reset` + `ports` + `msi` with their default timeouts) |
| `-amdxhci_dryrun` | Classify and report only: no MMIO writes, no PCI config writes, no NVRAM write |
| `-amdxhci_nvram_report` | Also write the result to NVRAM variable `amdxhci-result` (off by default) |

### Stage switches

| boot-arg | Effect |
|---|---|
| `-amdxhci_reset` / `-amdxhci_noreset` | Enable / disable HCRST (disabling HCRST also skips ring zeroing) |
| `-amdxhci_ports` / `-amdxhci_noports` | Enable / disable port change-bit and RxDetect cleanup |
| `-amdxhci_msi` / `-amdxhci_nomsi` | Enable / disable MSI/MSI-X enable-bit cleanup |
| `-amdxhci_nohalt` | Do not halt (clear RS, wait for HCH) |
| `-amdxhci_nohandoff` | Do not do the LEGSUP hand-off |
| `-amdxhci_nowrc` / `-amdxhci_wrc` | Disable / enable stale `PORTSC.WRC` cleanup (default on) |
| `-amdxhci_rxdetect_all` | Force every port back to RxDetect, not just stuck ones |
| `-amdxhci_noforcehandoff` | On `BIOS_OWNED` timeout, do not force-clear the semaphore; set `kFlagHandoffTimeout` and return |
| `-amdxhci_flr` / `-amdxhci_noflr` | Enable / disable PCIe Function Level Reset (default off) |

### Timeouts and numbers

| boot-arg | Default | Meaning |
|---|---|---|
| `amdxhci_cnr_ms=N` | 5000 (minimal) / 1200 (full) | wait for `USBSTS.CNR` clear |
| `amdxhci_handoff_ms=N` | 1000 | wait for `BIOS_OWNED` clear |
| `amdxhci_reset_ms=N` | 1000 | wait for `HCRST` self-clear |
| `amdxhci_flr_ms=N` | 200 | wait for FLR completion |
| `amdxhci_d0_ms=N` | 120 (minimal) / 10 (full) | settle delay after D3→D0, capped at 5000 |
| `amdxhci_retries=N` | — | kept for compatibility; no effect (reset is never retried) |
| `amdxhci_log=N` | 1 | `0` suppresses the core's report line; `>=1` logs it. There is no per-stage verbose log; the kext always logs its own versioned line |

`halt_ms` has no boot-arg; only the profile defaults (100 / 250).

### Test-only (verifying the chain on non-AMD hardware)

| boot-arg | Effect |
|---|---|
| `-amdxhci_anyvendor` | Let `probe()` match a vendor other than `0x1022` |
| `-amdxhci_anydev` | Let `probe()` match a device other than `0x1639` |

Without `dryrun`, `start()` still refuses to touch a non-AMD controller. Use both only with `-amdxhci_dryrun` to verify entry point → class registration → personality → start → report.

## 3. Report line

Format:

```
<status> <vendor>:<device> cap=<CapLength> ver=<HCIVersion> ports=<N> slots=<N> mode=min|full
  [legs=<XECP offset>] ho=<ok|forced|fail|none> [flr=ok|fail] [wrc=<N>]
  rst=<skip|ok/<N>ms|fail> rx=<skip|mask> [rxhi=<mask>] msi=<skip|N> t=<ms> flags=0x<hex>
```

- `status`: `ok` (0), `warn` (1), `bailed` (2).
- With `mode=min`, `rst=skip rx=skip msi=skip` and `rxhi` is omitted.
- `ho`: `forced` (forced clear of `BIOS_OWNED` after timeout), `fail` (hand-off timeout, typically with `-amdxhci_noforcehandoff`), `none` (no LEGSUP capability), `ok`.
- `flr` appears only when FLR succeeded or timed out; `wrc` only when a WRC was cleared.
- `msi`: 1 = MSI disabled, 2 = MSI-X disabled, 3 = both.
- Example (minimal): `ok 0x1022:0x1639 cap=0x40 ver=0x0110 ports=6 slots=64 mode=min legs=0x110 ho=ok wrc=1 rst=skip rx=skip msi=skip t=12 flags=0x00100080`
- Example (full): `ok 0x1022:0x1639 cap=0x40 ver=0x0110 ports=6 slots=64 mode=full legs=0x110 ho=ok rst=ok/20ms rx=0x00000024 rxhi=0x0 msi=3 t=20 flags=0x00003d80`

## 4. Flag bits

| Bit | Name | Meaning |
|---|---|---|
| `0x000001` | `kFlagPhantom` | Phantom controller; nothing was written |
| `0x000002` | `kFlagBailSafe` | Classification failed, bail-safe path (no writes) |
| `0x000004` | `kFlagRegFault` | MMIO read back all-ones/all-zeros, registers unreachable |
| `0x000008` | `kFlagCnrTimeout` | CNR did not clear within the timeout |
| `0x000010` | `kFlagLegacyMissing` | No LEGSUP in the extended capability chain |
| `0x000020` | `kFlagHandoffForced` | BIOS would not let go; ownership taken by force (normal) |
| `0x000040` | `kFlagHandoffTimeout` | Hand-off timed out (with `-amdxhci_noforcehandoff`) |
| `0x000080` | `kFlagHalted` | Controller halted (HCH observed) |
| `0x000100` | `kFlagResetOk` | HCRST completed |
| `0x000200` | `kFlagResetTimeout` | HCRST did not self-clear within the timeout |
| `0x000400` | `kFlagRingsZeroed` | CRCR/DCBAAP/CONFIG zeroed |
| `0x000800` | `kFlagPortsCleared` | Port change bits cleared |
| `0x001000` | `kFlagRxDetectForced` | At least one port forced back to RxDetect |
| `0x002000` | `kFlagMsiOff` | MSI/MSI-X enable bits cleared |
| `0x004000` | `kFlagSkew` | Register fault during the port loop |
| `0x008000` | `kFlagDryRun` | Dry run: zero writes by design |
| `0x010000` | `kFlagFlrOk` | PCIe FLR completed |
| `0x020000` | `kFlagFlrSkipped` | No PCIe capability or FLR not supported |
| `0x040000` | `kFlagFlrTimeout` | FLR did not complete in time |
| `0x080000` | `kFlagMinimal` | Defined, currently unused |
| `0x100000` | `kFlagWrcFixed` | Stale `PORTSC.WRC` cleared |
| `0x200000` | `kFlagHaltTimeout` | Timed out waiting for HCH |
| `0x400000` | `kFlagUnsafeState` | Live state failed a safety prerequisite (e.g. reset in flight); stopped |

`status` is `warn` when any of `kFlagCnrTimeout`, `kFlagResetTimeout`, `kFlagHandoffTimeout`, `kFlagRegFault`, `kFlagSkew`, `kFlagFlrTimeout`, `kFlagHaltTimeout`, `kFlagUnsafeState` is set. `kFlagHandoffForced` is not an error.

## 5. ioreg properties and NVRAM

Properties on the controller (`IOPCIDevice`):

| Property | Value |
|---|---|
| `amdxhci-ran` | `true`: `start()` reached the withdraw path |
| `amdxhci-preflight-enabled` | `true`: `pf_run()` started |
| `amdxhci-version` | `3.1.1` |
| `amdxhci-mode` | `min` or `full` |
| `amdxhci-pm` | `d0` / `d3hot->d0` / `d2->d0` / `d1->d0` / `no-pm-cap` / `dryrun` |
| `amdxhci-d0-ms` | D0 settle delay used this run (not on dry run) |
| `amdxhci-preflight` | Report line; or `no BAR0 mapping` / `skipped: not an AMD controller` / `disabled by boot-arg` |
| `amdxhci-status` / `-flags` / `-ports` / `-legacy-cap` / `-reset-attempts` / `-total-ms` / `-bar-bytes` / `-hci-version` | Numeric report fields |
| `amdxhci-dryrun` | `true`: this run was a dry run |
| `amdxhci-flr` | `disabled` / `ok` / `timeout` / `not-supported` |
| `amdxhci-phantom` | `true`: classified as phantom controller |

NVRAM: only with `-amdxhci_nvram_report` and not a dry run, written to `amdxhci-result` as `<report line>|st=<status>|fl=0x<flags>`, for example:

```
v3.1.1 ok 0x1022:0x1639 cap=0x40 ver=0x0110 ports=6 slots=64 mode=min legs=0x110 ho=ok wrc=1 rst=skip rx=skip msi=skip t=12 flags=0x00100080|st=0|fl=0x100080
```

## 6. Verification commands

```bash
kmutil showloaded --list-only | grep -i amdxhci
ioreg -rc IOPCIDevice -l | grep -E 'amdxhci-(preflight|status|flags|mode|ran|version)'
log show --last boot --predicate 'eventMessage CONTAINS "AMDXHCIPreflight"' --info | tail -10
nvram -p | grep amdxhci          # only with -amdxhci_nvram_report
```
