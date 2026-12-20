# 构建与测试

## 1. 环境

- 宿主侧单测：任意带 C++ 编译器的系统（macOS、Linux/WSL 均可）。
- 语法检查：任意带 clang++ 的系统（用仓库内的假 IOKit 头）。
- 构建 kext：macOS + Command Line Tools（不需要完整 Xcode）；`kext/build.sh` 用 SDK 里的 Kernel.framework 头，`clang++ -mkernel -nostdlib -r -Xlinker -kext` 直接产出 `MH_KEXT_BUNDLE`，最后 ad-hoc 签名。
- 构建 GUX kext（旧路径）：macOS + CLT（`gux/build_gux.sh`），或完整 Xcode（`build-all.sh` 会自动用 `xcodebuild`）。

## 2. 一键构建

```bash
./build-all.sh              # 单测 + AMDXHCIPreflight.kext + GenericUSBXHCI.kext，产物在 out/
./build-all.sh --core-only  # 只跑宿主侧单测（Linux 也能跑）
```

`out/` 下有 `AMDXHCIPreflight.kext`、`GenericUSBXHCI.kext`（若 GUX 构建成功）和 `build-report.txt`。

单独构建：

```bash
cd core && bash build_and_test.sh          # 单测
cd kext/syntax-check && ./check.sh         # kext 类型检查（假 IOKit 头）
cd kext && bash build.sh                   # -> kext/AMDXHCIPreflight.kext
cd gux && bash build_gux.sh <源码树> <输出目录>
```

## 3. 测试

`core/test_amdxhci.cpp` 用模拟的 AMD xHC 跑 **22 个场景 / 139 checks**：

- 健康控制器、幻影控制器（全 1 / 全 0）、BAR 过小、无 LEGSUP
- BIOS 不放手（默认强制清 / `noforcehandoff`）、reset 卡死、reset 慢、CNR 慢 / 永不清
- 强制 RxDetect、全开关关闭、干跑（零写入）、FLR 成功 / 不支持 / 超时
- 报告行、32 端口、halt + reset 双卡死、最小 profile（默认）、PORTSC.WRC

`core/build_and_test.sh` 跑 7 组配置：`g++` / `clang++` × `c++98` / `c++11` / `c++17`，加 `clang++` ASan+UBSan；当前全部 PASS。

`kext/syntax-check/check.sh` 用 `kext/syntax-check/stub/` 里的假 IOKit 头，以 `c++11` / `c++14` / `c++17` 三组编译 `kext/AMDXHCIPreflight.cpp`，不需要 Mac 或 SDK。

## 4. kext 构建细节

`kext/build.sh` 处理了几处非直觉的链接细节（否则会卡在 `kexts must have a _kmod_info symbol` 或 `Failed to bind '__realmain'`）：

1. `_kmod_info` 必须由 kext 自己定义（`kext/kmod_info.c`）——`libkmod.a` 的 `c_start.o` 里它只是未定义引用。
2. `__realmain` 也必须自己定义：`c_start.o` 的 `__start` 是 `rax = __realmain; jmp [rax]`，即它读一个「首字段为入口函数指针」的结构。
3. `Info.plist` 必须声明 `com.apple.iokit.IOPCIFamily`（2.6），否则 `IOPCIDevice::metaClass` 绑定失败。
4. `__realmain` **不会**自己遍历 `__DATA,__mod_init_func`：`OSKext::start()` 会在调用 `kmod_info->start` 前通过 `OSRuntimeInitializeCPP()` 跑构造器；重复跑会让 `OSMetaClass` 报 `preModLoad() wasn't called`。入口只打一行 `entry ok` 日志。

## 5. GUX 补丁生成

```bash
python3 gux/gen_patch.py /path/to/GUX-RyzenXHCIFix
```

幂等、严格锚点：每个锚点必须恰好命中一次，否则中止。它会复制当前 `core/AMDXHCIPreflight.h` 到 `GenericUSBXHCI/`、在 `V1Pure.cpp` 插入 adapter、把 `configWrite16` 改成读-改-写并插入 preflight + 让位、恢复 `b7c0850` 注释掉的大括号、把 `IOProbeScore` 从 1 改到 10000。

修改 `core/AMDXHCIPreflight.h` 后请重新生成 `gux/GUX-Preflight.patch`，保证静态补丁与核心同步。

## 6. CI

`.github/workflows/build.yml` 有三个 job：

- `core-tests`：在 macOS runner 上跑 `core/build_and_test.sh`。
- `standalone`：`kext/syntax-check/check.sh` → `kext/build.sh` → 检查产物并上传 `AMDXHCIPreflight-kext`。
- `gux`：clone GUX-RyzenXHCIFix → 应用补丁 → `xcodebuild` → 上传 `GenericUSBXHCI-patched-kext`。

## 7. 目录

```
build-all.sh
core/AMDXHCIPreflight.h       preflight 核心
core/test_amdxhci.cpp         宿主侧单测
core/build_and_test.sh        7 组编译 + sanitizer
kext/AMDXHCIPreflight.cpp     独立 kext
kext/Info.plist               版本 3.1.1，IOPCIPrimaryMatch 0x16391022
kext/kmod_info.c              _kmod_info / __realmain
kext/build.sh                 clang++ 构建 + ad-hoc 签名
kext/syntax-check/            假 IOKit 头 + check.sh
gux/GUX-Preflight.patch       静态补丁（由 gen_patch.py 生成）
gux/gen_patch.py              幂等补丁生成器
gux/build_gux.sh              无 xcodebuild 构建 GUX
dist/                         预编译 OpenCore 包
docs/                         文档（zh-CN / en）
```
