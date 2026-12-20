# 安装（OpenCore）

## 前置条件

- OpenCore 注入（进 kernelcache、开机早期加载）。放进 `/Library/Extensions` 是开机后才加载的，对开机卡死没有帮助。
- 目标控制器：AMD Renoir / Lucienne / Cezanne xHCI `1022:1639`（`Info.plist` 只做 `0x16391022` primary match）。
- 删除或禁用 `GUX-RyzenXHCIFix` / `GenericUSBXHCI`：两者都碰同一个控制器，叠加只会更难排查。
- 不需要 SSDT 禁用 XHCI 控制器，也不需要改 ACPI。

## 1. 准备 kext

用仓库里的预编译包 `dist/Kexts/AMDXHCIPreflight.kext`，或在 macOS 上自己构建：

```bash
./build-all.sh          # 产物在 out/AMDXHCIPreflight.kext
# 或
cd kext && ./build.sh   # 产物在 kext/AMDXHCIPreflight.kext
```

## 2. 放到 EFI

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

`MinKernel 19.0.0` = Catalina 10.15 起；`MaxKernel` 留空表示不设上限。kext 依赖 `com.apple.kpi.*` 12.0.0 与 `com.apple.iokit.IOPCIFamily` 2.6，二进制里没有 `LC_BUILD_VERSION` / `LC_VERSION_MIN_MACOSX`。兼容范围与实测情况见 [兼容性与边界](COMPATIBILITY.md)。

改完用 `plutil -lint config.plist` 校验。

## 4. 首次启动：先干跑（零写入）

第一次上车建议在 `boot-args` 加：

```
-amdxhci_dryrun
```

`-amdxhci_dryrun` 让 preflight 只做分类和报告：不写 MMIO、不写 PCI 配置、不写 NVRAM（核心 `Run()` 内部强制关闭所有写路径，不依赖调用方自觉）。报告里会带 `dry` 标志（`kFlagDryRun`，0x8000）和 `"amdxhci-dryrun" = true`。

验证通过后去掉 `-amdxhci_dryrun` 重启，才是真正动硬件的那一次。

> 想在非 AMD 机器上验证「入口点 → 类注册 → personality 匹配 → start → 报告」这条链，再加 `-amdxhci_anyvendor`（以及 `-amdxhci_anydev`）。没有 dryrun 时 `start()` 会拒绝在非 AMD 控制器上动硬件。

## 5. 开机验证

```bash
# 1) kext 是否加载
kmutil showloaded --list-only | grep -i amdxhci

# 2) 入口是否跑到（kmod_info.c 的 IOLog）
log show --last boot --predicate 'eventMessage CONTAINS "AMDXHCIPreflight"' --info | tail -5
# 期望看到: AMDXHCIPreflight: entry ok (classes registered by OSRuntimeInitializeCPP)
#           AMDXHCIPreflight: v3.1.1 ok 0x1022:0x1639 ...

# 3) 控制器上的属性（说明 start() 真的被调用了）
ioreg -rc IOPCIDevice -l | grep -E 'amdxhci-(preflight|status|flags|mode|ran|version|phantom|dryrun)'
# 期望: "amdxhci-ran" = true
#       "amdxhci-version" = "3.1.1"
#       "amdxhci-preflight" = "ok 0x1022:0x1639 cap=0x40 ver=0x0110 ports=6 slots=64 mode=min legs=0x110 ho=ok rst=skip rx=skip msi=skip t=12 flags=0x00000080"

# 4) 可选：NVRAM 报告（只有加了 -amdxhci_nvram_report 才有）
nvram -p | grep amdxhci
```

报告行与 flags 解读见 [开关与报告](BOOT-ARGS.md)。

### 现象对照

| 现象 | 含义 |
|---|---|
| 没有 `entry ok` | kext 没被注入/没加载 → 检查 `Kernel → Add` 与 `Enabled` |
| 有 `entry ok` 但没有 `amdxhci-preflight` 属性 | personality 没匹配上 → 确认控制器是 `1022:1639`，或检查是否被别的驱动抢了 |
| `status=bailed`、`flags` 带 `0x1` | 判为幻影控制器（BAR0 不可用）→ 是 ACPI/PCI 资源分配问题，不是本 kext 的问题 |
| `ho=fail` | 交权超时；加了 `-amdxhci_noforcehandoff` 时会这样，否则应为 `ho=forced` 或 `ho=ok` |
| `rst=fail` 或 `flags` 带 `0x200` | HCRST 未完成（完整 profile） |
| `mode=min` 且一切正常，但开机仍偶发卡 | 试 `-amdxhci_full` 或单项开关二分，见 [开关与报告](BOOT-ARGS.md) |

## 6. 回滚与卸载

| 手段 | 做法 |
|---|---|
| 最快 | `boot-args` 加 `-amdxhci_off`：完全跳过 preflight（kext 仍加载并让位） |
| 停用 | `Kernel → Add` 里把该项 `Enabled` 改成 `false` |
| 卸载 | 从 `Kernel → Add` 删除该项，并删除 `EFI/OC/Kexts/AMDXHCIPreflight.kext` |

## 7. 旧路径：给 GUX-RyzenXHCIFix 打补丁（仅旧 macOS）

> macOS 26 (Tahoe) 上 GUX 本身无法加载（缺少 `IOUSBControllerV3` 符号），这条路只在还能加载 GUX 的旧系统上有意义。macOS 26 请用独立 kext。

```bash
git clone https://github.com/RattletraPM/GUX-RyzenXHCIFix
cd GUX-RyzenXHCIFix
git apply /path/to/amdxhci-preflight/gux/GUX-Preflight.patch
# 或运行幂等生成器（锚点命中数不为 1 就中止）：
# python3 /path/to/amdxhci-preflight/gux/gen_patch.py "$PWD"
make        # 需要完整 Xcode；或使用 gux/build_gux.sh（仅 CLT）
```

补丁会：把 `core/AMDXHCIPreflight.h` 复制进 `GenericUSBXHCI/`、在 `V1Pure.cpp` 里插入 adapter（boot-arg 解析 + `amdxhci::Run` + 结果写入 provider 属性）、把原来那处写 PCI Command 改成读-改-写（只开 memory decoding）、恢复被 `b7c0850` 注释掉的大括号、把 `IOProbeScore` 从 1 提到 10000。补丁后 GUX 在早期初始化里跑完 preflight 再退出，让 `AppleUSBXHCIPCI` 接手。

`gux/GUX-Preflight.patch` 由 `gux/gen_patch.py` 生成；修改 `core/AMDXHCIPreflight.h` 后请重新生成补丁，保证与核心同步。
