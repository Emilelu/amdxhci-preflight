# How it works

## 1. The problem

On AMD boards the UEFI often does not hand the xHC over to the OS cleanly at `ExitBootServices`. Apple's `AppleUSBXHCIPCI` assumes it starts from a quiescent controller and neither checks nor handles `USBLEGSUP`. If the firmware leftovers hit any of the following, the driver spins for a long time early in boot (frozen cursor, stalled progress bar, black screen after `IOConsoleUsers`):

| # | Leftover | Consequence |
|---|---|---|
| 1 | `USBLEGSUP.BIOS_OWNED` still set, USB SMI enables still on | BIOS SMIs keep touching port state, HCRST / port reset is interrupted repeatedly |
| 2 | `USBSTS.CNR` (Controller Not Ready) not cleared | HCRST has no effect, the driver waits forever |
| 3 | Ports stuck in Polling / Recovery / HotReset / Compliance | port reset times out |
| 4 | Firmware `CRCR` / `DCBAAP` still point at memory no longer owned by the OS | the controller may DMA into stale rings |
| 5 | Firmware enabled MSI/MSI-X but interrupts are not routed | waits for an interrupt that never arrives |
| 6 | Controller left in D3 or with memory decoding off | touching MMIO in that state wedges the boot |

Intel machines usually hand the xHC over cleanly (`USBLEGSUP` hand-off, SMIs masked, ports back in RxDetect), which is why the issue is concentrated on AMD and why the hang location depends on what firmware left behind.

## 2. The GUX-RyzenXHCIFix "fix" was a side effect

Upstream [GUX-RyzenXHCIFix](https://github.com/RattletraPM/GUX-RyzenXHCIFix) commit `b7c0850` commented out the braces of this check in `GenericUSBXHCI/V1Pure.cpp`'s `UIMInitialize()`, making the function **unconditionally** bail out early:

```cpp
//if (!_filterInterruptSource) {
    IOLog("%s: Unable to create filterInterruptEventSource\n", __FUNCTION__);
    UIMFinalize();
    return kIOReturnNoResources;
//}
```

`start()` fails → IOKit tries the next candidate → `AppleUSBXHCIPCI` binds.

Before that exit point it had only: mapped BAR0, `SetVendorInfo()`/`GetErrataBits()`, written PCI `Command = MemorySpace` (**a plain write, not an OR** — it clears bus mastering), read `HCSParams`, called `findInterruptIndex()`, created and dropped an `IOFilterInterruptEventSource`.

None of the steps that actually make the controller usable ran: `TakeOwnershipFromBios()`, `ResetController()`, `InitializePorts()`, clearing rings / DCBAA, disabling MSI. So Apple's driver saw whatever state firmware left; "sometimes boots, sometimes not" depended on the leftover state and on which of the two xHCs probed first.

> Correction on offsets: GUX's `USBLEGSUP` offset was **not** wrong. Per Linux `xhci-ext-caps.h`, `USBLEGSUP` is the first dword of the structure (`cap+0`, sharing the dword with capId/next) and `USBLEGCTLSTS` is at `cap+4`; GUX's `Read32Reg(_pUSBLegSup)` / `Write32Reg(_pUSBLegSup+1, …)` are correct. The bug is that it never reached that code.

### Why disabling one controller with an SSDT helps

AMD platforms usually have two xHCs (CPU side + chipset side). Both `IOPCIDevice`s probe/start in parallel and share the PCIe link and ACPI power state; disabling one removes a competitor and shrinks the race window. This is an inference from the symptom, not a captured trace; the preflight replaces timing dependence with deterministic actions so one or two controllers no longer matter.

## 3. GUX does not work on macOS 26 (Tahoe)

Measured on macOS 26.7.3:

- `IOUSBFamily` was renamed to `IOUSBHostFamily`; GUX's dependency declaration fails to resolve.
- Even after renaming the dependency, the Tahoe kernel collection exports no `IOUSBControllerV3` and no `IOUSBControllerIsochListElement::gMetaClass` (`nm BootKernelExtensions.kc | grep -c IOUSBControllerV3` is 0); loading fails with `Cannot find symbol for metaclass ...`.
- GUX is built on `IOUSBControllerV3` and a 10.10 vtable layout; structs/vtables grow every release, and mismatched offsets write garbage — which explains the intermittent hangs starting after Sonoma.

So **macOS 26 requires the standalone kext** (option B). The patch path under `gux/` only applies to older systems where GUX can still load.

## 4. Standalone kext design

`kext/AMDXHCIPreflight.cpp` is an `IOService` subclass:

- `probe()` matches only `vendor 0x1022` + `device 0x1639` (`IOPCIPrimaryMatch = 0x16391022` in `Info.plist`), `IOProbeScore = 10000`, and touches no MMIO (probe runs before device access is serialised).
- It does not inherit from `IOUSBController`, so a vtable compiled against 10.x headers can never stand in front of a newer kernel.
- `start()` runs the preflight and **always `return false`**: IOKit detaches this candidate and starts the next one in the default match category, `AppleUSBXHCIPCI`.
- No `IOMatchCategory` is set, so it shares the default match category with `AppleUSBXHCIPCI` — that is what guarantees "preflight first, then hand over".
- Depends only on `com.apple.kpi.iokit` / `com.apple.kpi.libkern` (12.0.0) and `com.apple.iokit.IOPCIFamily` (2.6).

## 5. Preflight stages

The core lives in `core/AMDXHCIPreflight.h`: header-only, IOKit-free, allocation-free, no libc; every register access goes through the `amdxhci::Io` callback table, so the same code runs host-side against a simulated controller.

### 5.1 Classify (all profiles)

- `BAR0 < 4K`, registers reading all-ones/all-zeros, `CapLength` outside `0x20..0xFC`, HCI version outside `0x0090..0x0140`, 0 or >127 ports, 0 slots, port block past the BAR → phantom controller, set `kFlagPhantom`, exit with **zero writes**.
- This also covers an empty PCI slot matched by class: writing registers to a phantom device hangs the boot.

### 5.2 Minimal profile (default)

`MinimalDefaults()` enables `handoff`, `halt`, `portsc_wrc`; everything else is off.

| Order | Action | Notes |
|---|---|---|
| 0 | PCI side (kext `pf_pci_prepare`) | Enable memory decoding only (bus mastering untouched); if a PM capability exists and the function is not in D0, write D0, `IOSleep(d0_ms)` (120 ms default in minimal), then confirm memory decoding |
| 1 | `do_handoff()` | Walk extended capabilities from `HCCParams.XECP` to capId=1; write `cap+4` to mask SMIs (keep read-only bits, W1C event bits); set `OS_OWNED`; wait for `BIOS_OWNED` clear (`handoff_ms` 1000). On timeout, force `(sup \| OS) & ~BIOS` and set `kFlagHandoffForced`; with `-amdxhci_noforcehandoff`, only set `kFlagHandoffTimeout` and return |
| 2 | CNR | Only when `USBSTS.CNR` was set at entry (or reset is enabled), wait for CNR clear (`cnr_ms` 5000); timeout sets `kFlagCnrTimeout` and stops further programming |
| 3 | `do_halt()` | If `USBCMD.RST` is set → `kFlagUnsafeState`, no write; clear `RS/INTE/HSEE/EWE`, wait for `USBSTS.HCH` (`halt_ms` 100); timeout sets `kFlagHaltTimeout` and stops |
| 4 | `do_portsc_wrc()` | Per port read `PORTSC`; if `WRC` is set, write back only `(psc & kPortWriteBack) \| WRC`, preserving connect/enable/power/other change bits; all-zero reads set `kFlagRegFault` |

### 5.3 Full profile (`-amdxhci_full` or individual switches)

Adds on top of minimal (`Defaults()`):

- `cnr_ms=1200`, `halt_ms=250`, `d0_ms=10`.
- **HCRST** (`do_reset`): requires `USBCMD` RS/RST clear, CNR clear, halted; otherwise `kFlagUnsafeState`; write `HCRST`, wait for self-clear (`reset_ms` 1000), wait for CNR clear, verify state again. **One attempt only**; a timeout sets `kFlagResetTimeout` and stops — an unknown reset state is never retried.
- **Zero rings** (`do_zero_rings`): only after a successful reset with no timeout/register fault, after re-verifying quiescence, write `CRCR=0`, `DCBAAP=0`, `CONFIG=0`.
- **Port cleanup** (`do_ports`): W1C `USBSTS` change bits; per port write `(psc & kPortWriteBack) \| change bits`; if PLS is Polling/Recovery/HotReset/Compliance/Loopback (or `-amdxhci_rxdetect_all`), write RxDetect with `LWS`.
- **Disable MSI/MSI-X** (`do_msi`): walk PCI capabilities, clear MSI `MC.bit0` and MSI-X `MC.bit15`.
- **Optional FLR** (`-amdxhci_flr`): PCIe Function Level Reset before everything else (`flr_ms` 200); no PCIe capability or no FLR support sets `kFlagFlrSkipped`.

> Why reset / ports / msi are off by default: `AppleUSBXHCIPCI` resets and reprograms the controller itself when it attaches; a second, differently shaped reset only adds risk. The minimal profile does only what Linux `pci-quirks.c:quirk_usb_handoff_xhci()` does to Renoir.

### 5.4 Timeouts and status

- Every wait has its own budget (`handoff_ms`, `cnr_ms`, `halt_ms`, `reset_ms`, `flr_ms`). There is **no** global hard ceiling; `max_total_ms` is recorded but not enforced by the current code.
- Any timeout, register fault or unsafe state makes `status` `warn`; only `kFlagHandoffForced` is not an error (it is the normal outcome).
- Unsafe orderings (zeroing rings after a failed reset, writing ports while the controller runs) are blocked by guards that set `kFlagUnsafeState` and stop.

## 6. Report

Each run produces one report line, published in ioreg properties, the kernel log, and optionally NVRAM. Format, flag bits and all boot args are in [Boot args & report](BOOT-ARGS.md).
