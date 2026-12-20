# Install (OpenCore)

## Requirements

- OpenCore injection (into kernelcache, loaded early in boot). Dropping the kext into `/Library/Extensions` loads it after boot and does nothing for a boot hang.
- Target controller: AMD Renoir / Lucienne / Cezanne xHCI `1022:1639` (`Info.plist` does a `0x16391022` primary match only).
- Remove or disable `GUX-RyzenXHCIFix` / `GenericUSBXHCI`: both touch the same controller, stacking them only makes diagnosis harder.
- No SSDT to disable an XHCI controller and no ACPI changes are needed.

## 1. Get the kext

Use the prebuilt `dist/Kexts/AMDXHCIPreflight.kext`, or build it on macOS:

```bash
./build-all.sh          # output: out/AMDXHCIPreflight.kext
# or
cd kext && ./build.sh   # output: kext/AMDXHCIPreflight.kext
```

## 2. Put it in the EFI

```
EFI/OC/Kexts/AMDXHCIPreflight.kext
```

## 3. config.plist → Kernel → Add

```xml
<dict>
    <key>Arch</key>           <string>x86_64</string>
    <key>BundlePath</key>     <string>AMDXHCIPreflight.kext</string>
    <key>Comment</key>        <string>AMD xHCI preflight (no SSDT needed)</string>
    <key>Enabled</key>        <true/>
    <key>ExecutablePath</key> <string>Contents/MacOS/AMDXHCIPreflight</string>
    <key>MaxKernel</key>      <string></string>
    <key>MinKernel</key>      <string>19.0.0</string>
    <key>PlistPath</key>      <string>Contents/Info.plist</string>
</dict>
```

`MinKernel 19.0.0` = Catalina 10.15 and later; an empty `MaxKernel` means no upper limit. The kext requires `com.apple.kpi.*` 12.0.0 and `com.apple.iokit.IOPCIFamily` 2.6; its binary has no `LC_BUILD_VERSION` / `LC_VERSION_MIN_MACOSX`. See [Compatibility & limits](COMPATIBILITY.md) for the support range and what has actually been run.

Validate with `plutil -lint config.plist`.

## 4. First boot: dry run first (zero writes)

For the first boot add to `boot-args`:

```
-amdxhci_dryrun
```

`-amdxhci_dryrun` makes the preflight classify and report only: no MMIO writes, no PCI config writes, no NVRAM write (the core `Run()` forces every write path off by itself). The report carries the `dry` flag (`kFlagDryRun`, 0x8000) and `"amdxhci-dryrun" = true`.

Once that works, remove `-amdxhci_dryrun` and reboot for the real run.

> To verify the chain (entry point → class registration → personality match → start → report) on a non-AMD machine, add `-amdxhci_anyvendor` (and `-amdxhci_anydev`). Without dry run, `start()` refuses to touch hardware on a non-AMD controller.

## 5. Verify after boot

```bash
# 1) is the kext loaded?
kmutil showloaded --list-only | grep -i amdxhci

# 2) did the entry point run? (IOLog from kmod_info.c)
log show --last boot --predicate 'eventMessage CONTAINS "AMDXHCIPreflight"' --info | tail -5
# expect: AMDXHCIPreflight: entry ok (classes registered by OSRuntimeInitializeCPP)
#         AMDXHCIPreflight: v3.1.1 ok 0x1022:0x1639 ...

# 3) properties on the controller (proves start() ran)
ioreg -rc IOPCIDevice -l | grep -E 'amdxhci-(preflight|status|flags|mode|ran|version|phantom|dryrun)'
# expect: "amdxhci-ran" = true
#         "amdxhci-version" = "3.1.1"
#         "amdxhci-preflight" = "ok 0x1022:0x1639 cap=0x40 ver=0x0110 ports=6 slots=64 mode=min legs=0x110 ho=ok rst=skip rx=skip msi=skip t=12 flags=0x00000080"

# 4) optional: NVRAM report (only with -amdxhci_nvram_report)
nvram -p | grep amdxhci
```

See [Boot args & report](BOOT-ARGS.md) for the report line and flag decoding.

### Symptom table

| Symptom | Meaning |
|---|---|
| No `entry ok` | kext not injected / not loaded → check `Kernel → Add` and `Enabled` |
| `entry ok` but no `amdxhci-preflight` property | personality did not match → confirm the controller is `1022:1639`, or check whether another driver claimed it first |
| `status=bailed`, `flags` has `0x1` | classified as a phantom controller (BAR0 unusable) → ACPI/PCI resource problem, not this kext |
| `ho=fail` | hand-off timed out; expected when `-amdxhci_noforcehandoff` is set, otherwise expect `ho=forced` or `ho=ok` |
| `rst=fail` or `flags` has `0x200` | HCRST did not complete (full profile) |
| `mode=min` and everything looks fine but boot still hangs intermittently | try `-amdxhci_full` or bisect with individual switches, see [Boot args & report](BOOT-ARGS.md) |

## 6. Rollback and uninstall

| Action | How |
|---|---|
| Fastest | add `-amdxhci_off` to `boot-args`: preflight is skipped entirely (the kext still loads and withdraws) |
| Disable | set the `Kernel → Add` entry `Enabled` to `false` |
| Uninstall | remove the `Kernel → Add` entry and delete `EFI/OC/Kexts/AMDXHCIPreflight.kext` |

## 7. Legacy path: patch GUX-RyzenXHCIFix (older macOS only)

> On macOS 26 (Tahoe) GUX itself cannot load (missing `IOUSBControllerV3` symbols), so this path only matters on older systems where GUX still loads. On macOS 26 use the standalone kext.

```bash
git clone https://github.com/RattletraPM/GUX-RyzenXHCIFix
cd GUX-RyzenXHCIFix
git apply /path/to/amdxhci-preflight/gux/GUX-Preflight.patch
# or run the idempotent generator (aborts unless every anchor matches once):
# python3 /path/to/amdxhci-preflight/gux/gen_patch.py "$PWD"
make        # needs full Xcode; or use gux/build_gux.sh (CLT only)
```

The patch copies `core/AMDXHCIPreflight.h` into `GenericUSBXHCI/`, inserts the adapter into `V1Pure.cpp` (boot-arg parsing + `amdxhci::Run` + properties on the provider), turns the plain PCI Command write into a read-modify-write (memory decoding only), restores the braces commented out by `b7c0850`, and raises `IOProbeScore` from 1 to 10000. After patching, GUX runs the preflight during early init and then exits so `AppleUSBXHCIPCI` takes over.

`gux/GUX-Preflight.patch` is generated by `gux/gen_patch.py`; after changing `core/AMDXHCIPreflight.h`, regenerate the patch so it stays in sync with the core.
