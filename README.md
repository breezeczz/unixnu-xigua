# UniXNU 设备适配 · 一加 Ace 2 Pro

本仓库是 UniXNU 的 `xigua` 设备适配仓库，面向一加 Ace 2 Pro（PJA110 / OP5943L1，Qualcomm SM8550）。这里维护板级配置、纯内核侧适配源码，以及极少量面向 UniXNU 自研 GPU 前端插件的补丁。其他机型的适配由各自的设备仓库维护，可从 UniXNU 的设备列表查找。 [UniXNU 主项目](https://github.com/UniXNU/UniXNU) · [设备列表](https://unixnu.com/devices/) · [SM8550 公共支持](https://github.com/UniXNU/UniXNU-sm8550-common)

## 当前主线

2026-11-24 选定的主线为 **iOS 27.0.1（24A446）Stage 5 · Dual-Ring No-Flicker**，使用 arm64e、16 KiB CPU 页、8 核和 8 GiB 内存，完全保留 Apple 原装 OS / SystemOS / Data 镜像与封印系统卷（零 Apple 用户态修改）。相比 2026-11-22 基线，当前主线完成了以下关键演进：

- **纯内核音频与触感栈（零用户态音频/触感插件）**：`XiguaIOA2Device` 直接在内核态向原装 `IOAudio2Family` / `audiomxd` 发布 `Speaker`、`Receiver`、`HPMic` 与 `Actuator` 四个端点，彻底移除了旧版用户态 `ShengAudio.pdev` 与 `XiguaHaptics.pdev`；SPMI 总线映射缓存直驱 PM8550B HAP525 线性马达，消除多秒触感延迟与播放卡顿/爆音。
- **上游 GPU 与 Metal2Vulkan 同步**：同步上游 `Adreno740`（`1c9029bc`）、`AdrenoMetal`（`c9ebd2fb`）、`metal2vulkan`（`46e7cc96`）与 `Mesa/Turnip`（`85fda3b3` + 24 个上游补丁），默认启用自动 GMEM/sysmem 与 concurrent binning，保留持久化着色器缓存。
- **120 Hz 流畅度与双环无闪烁修复（Smoothness R1–R5 + Dual-Ring No-Flicker）**：
  - 显示/GPU 双环无锁围栏同步（`both_rings=1`，跨全部进程跟踪 Ring 0 与 Ring 1）与 64 页物理段缓存维护前导 `dsb sy` 屏障，彻底消除桌面、今日视图、地图与聚焦搜索模糊层的画面闪烁；
  - 实机 12 连滑与视觉验收记录 1,426 次翻页、`map_errors=0`、`latch_errors=0`，稳态 120 Hz 达标率 91.0%，平均围栏等待 1.41 ms（`>=8 ms` 阻塞为 0）；
  - GPU 侧启用 SMMU `walk=1`、无锁 `BoImport`/`BoFree`、去重 `acquireImported` 与 8 档硬件表 GPU DCVS（550–680 MHz，触摸保持 3000 ms）；
  - CPU/L3 侧将 Cortex-X3 超大核（3.19 GHz）提升至逻辑 `cpu3`（Edge 调度器优先选取的首个性能核），配合 EPSS 满频与 1804 MHz L3；
  - 存储侧启用 `isssd=1`、IO 一致性 8 槽并行 UFS 读取、8×256 KiB 无锁回弹缓冲池与 WriteBooster（APFS `tx_flush` `owait` P95 降至 ~4.69–5.17 ms）。
- **系统集成与离线基带修复**：修复根 `SystemOS` `MNT_UNION` `getdirentries64` EOF 截断问题，恢复“设置”全部图标渲染与 `CoreImage` 运行时；ADT 根部补充标准 `SysCfg` 标识属性；修复 Stage 5 断开 USB CDC 后的离线基带启动阻塞。

构建版本、上游修订、SHA-256 及真机验证记录保存在 [mainline.json](mainline.json)。

## 板载硬件适配状态

以下状态限于 xigua 的 iOS 27.0.1（24A446）适配。表中注明了选定主线实测、同版本早期镜像实测和待验证的范围。

| 硬件 | 当前状态 | 待验证 |
| --- | --- | --- |
| 启动、CPU 与内存 | 主线实机可进入 iOS 并正常返回 Android（3/3 稳定 root 采样，0 panic）。8 核 8 GiB 内存，Cortex-X3 Prime（3.19 GHz）位于逻辑 `cpu3`，EPSS 满频与 1804 MHz L3 已实机验证。 | 整机 24 GiB 内存映射、长时间稳定性与系统休眠。 |
| UFS 与 APFS | 主线实机验证 128 GiB UFS ROM 启动、APFS Data 读写与检查点持久有效；IO 一致性 8 槽并行读（`mask=0x15554`）、`isssd=1`、8×256 KiB 缓冲池与 WriteBooster 已实机运行。 | 意外断电恢复与长期持久性。 |
| 屏幕与 Adreno 740 | 主线实机验证 120 Hz DPU 翻页、上游 Adreno740 / Metal2Vulkan / Turnip 渲染、主屏与设置全部图标正常显示及双环无闪烁（1,426 次翻页，稳态 120 Hz 91.0%，0 故障/挂起）。 | 重载 3D 场景持续高帧率、亮度调节与完整图形兼容性。 |
| 触摸与按键 | Synaptics S3910 物理触摸、底边返回主屏、PDC 中断，以及实体电源键、音量加（PMK8550 SID0 PON RESIN）与音量减（PM8550 SID1 GPIO6）均已通过同版本主线实机验证。 | 触摸延迟微调、边缘覆盖与长按组合键场景。 |
| WCN7850 Wi-Fi | 主线实机确认 `en0` 正常发布；同版本实机已验证 2.4 GHz / 5 GHz WPA2 连接、频段切换、重启后自动加入与 Safari 联网（含 5G SA 共存）。 | 热点、其他安全模式及休眠后重连。 |
| 蜂窝与双 SIM | 主线实机确认双卡 5G SA 驻网（`sub=0/1 NR=2/0`）并修复离线 USB 启动阻塞；同版本实机已验证双卡 AP-IMS 5G SA VoNR 通话、IMS 短信收发、IPv4/IPv6 数据与默认数据卡热切换。 | 更多运营商、其他网络制式与长期驻网。 |
| 音频 | 纯内核 `IOAudio2Device` 非侵入式适配（零用户态 `ShengAudio.pdev`），具备 4096 帧精确 16 KiB 环形缓冲、3 周期平滑 ZTS 收敛、ADSP DMA 锁相时钟与 2.5 s 功放热保持。同版本实机已验证连续扬声器铃声、双卡 VoNR 听筒/免提/物理麦克风及全量 `oslog` 零过载/零时钟重锚。 | 外部音频设备与更多第三方应用兼容性。 |
| 振动反馈 | 纯内核 `IOAudio2Device` `Actuator` 端点（Clock Domain 1）+ 缓存 SPMI 总线直驱 PM8550B HAP525（零用户态 `XiguaHaptics.pdev`）。同版本实机已验证即时键盘与系统触感、`fault=0/0` 及 `oslog` 零时钟域/过载报错。 | 更多系统与应用触感波形的实机覆盖。 |
| 蓝牙 | 主线实机确认 `bluetoothd` 准入与共享 SMMU 路径正常；同版本实机已验证系统设置搜索、数字配对及重启后复用配对重连。 | 选定主线镜像的完整配对复测、蓝牙音频、BLE 与更多外设。 |
| 电池与充电 | BQ28Z610 系列电量计与充电遥测已接入。早期实机使用墙充测得正向电池电流且 iOS 报告充电。 | 全电量范围、快充、温控与完整充电策略。 |
| USB | 主线实机已验证 USB CDC 实时调试通道，且 Stage 5 正常启动不再依赖主机 CDC DTR。 | 物理断线重连、panic 期间传输及其他 USB 功能。 |
| 相机、指纹与其他外设 | 相机（Plan B 仍在独立实验中）、指纹识别及 Touch ID、GNSS、NFC 与其他传感器均未列入当前主线的已验证功能。 | 补齐端到端实机验证。 |

## 仓库目录结构

早期的 `overrides/` 目录曾同时包含用户态音频 HAL 插件（`audio-hal`）与内核覆盖代码。随着音频和线性马达均迁移至纯内核 `IOAudio2Device` 实现、原装用户态保持零修改，本仓库已将目录结构调整为按运行态清晰划分：

- [board/](board/)：板级配置（`board.toml`、`feeds.toml`、`configs/xigua_ios27_16k_defconfig`）及基础板载驱动源码。本地设备专属的 APFS Data 卷 UUID 已留作占位符，由本地构建配置提供。
- [kernel/](kernel/)：**全部纯内核侧适配源码**（替代原 `overrides/`，不含任何用户态代码）：
  - `kernel/audio/`：纯内核 `IOAudio2Device`（`Speaker` / `Receiver` / `HPMic` / `Actuator`）、PM8550B HAP525 触感、ADSP PCM 与语音路由；
  - `kernel/display/`：DPU 双环无闪烁与中断驱动 GPU 围栏唤醒（`NativeLegacyDisplay.cpp`）；
  - `kernel/gpu/`：Adreno 740 16 KiB KMD 流畅度与双环无闪烁修复、8 档 GPU DCVS 与 SM8550 EPSS CPU/L3 调频；
  - `kernel/hid/`：PMK8550/PM8550 实体电源键与音量键及 HID 输入；
  - `kernel/modem/`：MPSS/GLINK/IMSDCM 内核侧 owner 与双卡 AP-IMS `wds-bridge`；
  - `kernel/ufs/`：IO 一致性 8 槽并行 UFS 读取、WriteBooster、无锁缓冲池与块设备；
  - `kernel/usb/`：Stage 5 离线基带启动修复与 USB CDC 调试通道。
- [patches/gpu-frontend/](patches/gpu-frontend/)：**当前仅存的用户态适配补丁**——面向 UniXNU 自研 `NativeAdrenoMetal.bundle` GPU Metal 前端插件的增量补丁（基于上游 `AdrenoMetal c9ebd2fb` 与 `metal2vulkan 46e7cc96`），以独立只读 GPU addon 挂载加载，不改动任何 Apple 原装用户态文件。
- [mainline.json](mainline.json)：上游修订、构建输入与产物 SHA-256、主机重打包及真机验证记录。
- 许可证见 [LICENSE](LICENSE) 及 [LICENSES/](LICENSES/)（包含 `ShengUfs`、`NativeAdreno` MIT 与 `NativeMetal` MIT 许可声明）。各源码文件保留其 SPDX 标记。

完整重建仍需原有私有构建树、匹配工具链与源码，以及自行准备的 Apple 系统输入和厂商固件。Apple 系统镜像、XNU 原厂源码、内核二进制、厂商固件、签名材料及设备原始日志均保存在 Git 之外。

## 核对本地启动镜像

在仓库根目录运行以下命令，并将最后一个参数换成本地镜像路径。它会核对文件大小和 SHA-256。

```sh
python3 - /path/to/boot.img <<'PY'
import hashlib
import json
import sys
from pathlib import Path

expected = json.loads(Path("mainline.json").read_text())["artifacts"]["boot_image"]
image = Path(sys.argv[1])
with image.open("rb") as stream:
    actual = hashlib.file_digest(stream, "sha256").hexdigest()
if image.stat().st_size != expected["bytes"] or actual != expected["sha256"]:
    raise SystemExit("启动镜像与所选主线不匹配")
print(actual)
PY
```

重打包生成的启动 nonce 和 UTC 时间会改变镜像哈希。选定主线镜像对应清单中的 `artifacts.boot_image`，真机实测镜像见 `device_verification.image_sha256`，同一内核的主机重打包核验见 `repack_verification`。
