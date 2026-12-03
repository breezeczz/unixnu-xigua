# UniXNU 设备适配 · 一加 Ace 2 Pro

本仓库是 UniXNU 的 `xigua` 设备适配仓库，面向一加 Ace 2 Pro（PJA110 / OP5943L1，Qualcomm SM8550）。这里维护板级配置、纯内核侧适配源码，以及极少量面向 UniXNU 自研 GPU 前端插件的补丁。其他机型的适配由各自的设备仓库维护，可从 UniXNU 的设备列表查找。 [UniXNU 主项目](https://github.com/UniXNU/UniXNU) · [设备列表](https://unixnu.com/devices/) · [SM8550 公共支持](https://github.com/UniXNU/UniXNU-sm8550-common)

## 当前主线

2026-12-03 选定的主线为 **iOS 27.0.1（24A446）Stage 5 · Route 3 Zero-Vulkan NativeMetal**，使用 arm64e、16 KiB CPU 页、8 核和 8 GiB 内存，完全保留 Apple 原装 OS / SystemOS / Data 镜像与封印系统卷（零 Apple 用户态修改）。相比 2026-11-24 的 Route 2（Metal2Vulkan + Turnip）主线，当前主线完成了以下关键演进：

- **GPU 前端全面切换至零 Vulkan NativeMetal（Route 3）**：
  - 基于上游 [`UniXNU/NativeMetal`](https://github.com/UniXNU/NativeMetal) `2077` 分支（`d339595`）构建单一扁平 arm64e iOS 27 插件 `NativeAdrenoMetal.bundle`（14.2 MB，5 文件只读 addon，单 CDHash `84625c35`，**彻底移除 `libvulkan` / Turnip / `metal2vulkan` 与 `m2v` 中间层**），直接经由 `air-to-nir` + `pm4-a740` + `metal-plan` 向 Adreno 740 KMD 提交原生 PM4 命令流；
  - 新增 `xigua_rust_arm64e.cpp` LLVM IR PAC 认证重写，通过 0 非认证 `blr`、0 `xpaci` 与 521 个 24A446 运行时导入严格审计；
  - 补齐 iOS 27 专属适配与根源修复：iOS GPU Family（`Apple1..3`，对 `RenderBox.framework` 隔离 `Apple3`，并在 iOS 上屏蔽 `Mac1`/`Mac2`/`Metal3`）、`iOS_GPUFamily1..5` 上报、`externFunctionNames`（metallib TYPE 5）、`air.sincos.*`/`air.sinpi.*`/`air.cospi.*`/`air.tanpi.*`/`air.modf.*` 内建函数、RenderPass 前置 `CP_MEMCPY` 解决 4B/8B 偏移 UBO 打包问题；
  - **重新启用纹理 BO 回收与 `<=64 KiB` 线性 2D 纹理/`MTLEvent` slab 零内核 BO 子分配**：移除 `NativeAdrenoMetalV2` 中对 `NM_RES_TEXTURE_2D` 对象池的硬禁用开关（补齐 UBWC 4.0 回收前像素清零 + flag 复位），并将 `<=64 KiB` 线性 2D 纹理及 `MTLEvent`/`MTLSharedEvent` 接入 256 KiB slab 视图子分配（双门控退休），降低内核态 `BO_ALLOC`/`BO_FREE` 与 SMMU TLB 刷屏开销；
  - **修复 Safari 闪退与 `ImageIO` `ASTCTwiddler` 纹理布局解码**：实现完整线性压缩纹理布局对象 `NMV2LinearTextureLayout`（`MTLTextureLayout`，覆盖 ASTC / ETC2 / EAC / BC1–BC7 块格式、`size`/`alignment`/`copyGranularity` 与双向线存拷贝）及 `-[MTLDevice newTextureLayoutWithDescriptor:isHeapOrBufferBacked:]`、`supportsExtendedXR10Formats`/`supportsExtendedYUVFormats`，并在 iOS 上隔离 `Mac1`/`Mac2`/`Metal3`，彻底消除 Safari 标签页缩略图/网页图片解码闪退及 `SpringBoard` `ASTC watermark ERROR` / `decodeRGBXFromTwiddled` 报错；
  - **修复 FP16 导数壁纸噪点**：Adreno A740 `cat5 dsx/dsy` 硬件不支持 16-bit FP16 导数，在 `air_to_nir.cpp` 将 `air.dfdx.f16`/`air.dfdy.f16`/`air.fwidth.f16` 提升至 `f32` 计算（`cov.f16f32` → `dsx/dsy (f32)` → `cov.f32f16`）并升级 `NM_AIR_CACHE_FORMAT_VERSION` 至 `v5`，彻底消除 `MercuryPosterExtension`（`celosia::fragmentShader`）壁纸高频噪点；
  - **消除应用冷启动/打开“设置”卡顿**：为 `backboardd` 开启实时执行线程、严格分离 GPU 双环优先级（合成器独占 Ring 0，普通应用默认 Normal/Low 落入 Ring 1），并开放 `/var/mobile/Library/Caches/com.apple.backboardd/air-v3`（`0755`）跨进程共享 AIR→IR3 磁盘缓存；实机滑动“设置”与 Safari 期间 76.8%–86% 帧命中 120 Hz（`<=8.5 ms`），`fence_ge_8ms` 增量为 `0`；
  - 实机连续多轮全应用验证（Safari 联网网页与滑动、无边记 + PencilKit 手写笔迹、音乐、股市、时钟、今日视图、App 切换器缩略图、地图 3D 地球、App Store、照片、天气、备忘录、设置、日历、控制中心 Liquid Glass 高斯模糊）0 驱动错误、0 GPU fault/hang、0 panic、`map_errors=0`、`latch_errors=0`。
- **纯内核音频与触感栈（零用户态音频/触感插件）**：`XiguaIOA2Device` 直接在内核态向原装 `IOAudio2Family` / `audiomxd` 发布 `Speaker`、`Receiver`、`HPMic` 与 `Actuator` 四个端点，彻底移除了旧版用户态 `ShengAudio.pdev` 与 `XiguaHaptics.pdev`；SPMI 总线映射缓存直驱 PM8550B HAP525 线性马达，消除多秒触感延迟与播放卡顿/爆音。
- **动态温控/调频、不限时常驻、USB 远程干净重启、启动期显示就绪屏障、持久化 AKS 保护、「文件」App 根挂载修复、120 Hz 流畅度、多任务快照兼容、充电显示、本地安全软件 AES 与 ColorOS 17 LUN4 蜂窝兼容内核基线（内核 `8254bc8f`）**：
  - **支持关闭自动重启定时（不限时常驻）并兼容基带控制准入**：在 `kernel/usb/XiguaRecovery.c` 支持 `xigua27-recovery-seconds=0` 禁用有限定时自动重启（保留每 2 秒 Gunyah 硬件看门狗正常喂狗，且向运行时子系统传递 30 天安全截止窗口 `~2.59×10^9 ms <= UINT32_MAX`，避免溢出 `absolutetime_to_nanoseconds` 导致 `xigua_baseband_control_context_ready()` 拒绝基带唤醒而卡在 `DMS mode=5`；测试镜像传 `60..1800` 或缺省仍维持有限回归定时）。
  - **新增 USB CDC 远程干净重启命令（`reboot.now`）**：在 `kernel/usb/vermeer_usb_debug.c` 与 `kernel/usb/XiguaRecovery.c` 新增主机端 CDC 串口命令 `reboot.now`，在不限时常驻模式下可由主机主动触发音频/充电/运行时安全退场、APFS Data 同步与 `reboot_kernel(RB_AUTOBOOT)` 干净重启回 Android。
  - **持久化 UFS-Data AKS 身份保护**：在 `kernel/security/XiguaKeystorePlatform27.cpp` 中，只要选中的持久化 UFS Data 卷已存在 `/private/var/.unixnu-aks-identity-v1`，即便 Stage 2 / 诊断镜像未显式传入 `xigua27-aks-data-identity=1` 也会自动以只读方式加载现有持久化身份，彻底杜绝意外回退随机 per-boot 密钥导致 `securityd` 报 `ks_crypt: e00002bc` 并丢弃已保存钥匙串/Wi-Fi 密码的问题。
  - **彻底消除开机 `backboardd` / `SpringBoard` 显示注册竞态重启**：定位到旧版 `GpuPowerProbe.cpp::zapEnd()` 遗留的 2 s 调试等待与 `XiguaRecovery.c` 2 s 首次轮询导致 `IOMobileFramebufferLegacy` 注册晚于 `backboardd` 调用 `iomfb_populate_all_display_infos()`（从而触发 `SpringBoard` `FBSDisplayMonitor.m:66 [displays count] > 0` 连续崩溃并令 `launchd` 在 +80 s 主动重启）；移除 `zapEnd()` 2 s 休眠、在 `XiguaRecovery.c` 中以 20 ms 轮询 UFS/Data 就绪并在 `kernel/security/XiguaKeystorePlatform27.cpp` (`xigua27_keystore_start_prelaunchd()`) 增加 `/sbin/launchd` 前的 GPU/Display 就绪屏障（8 s 有界超时），确保 `IOMobileFramebufferLegacy` 在 PID 1 启动前即注册完成。
  - **解决机身持续发热与热降频卡顿**：
    - `kernel/gpu/XiguaCpuFreq27.cpp`：默认启用动态 CPU/L3 DVFS（`gov=1`，消除原先全核锁死 1.67/2.71/3.19 GHz 与 L3 锁死 1804 MHz 的问题），增加 15 档 L3 动态调频、400 ms 80% 甜蜜点触摸升频、基于电池温度（`xigua27_battery_temp_centi_c`）的柔和温控封顶（`>=38.5°C` / `>=41.5°C` 提前平滑限频，避免撞上 SM8550 硬件 LMh 断崖降频）以及空闲 48 ms 自适应轮询；
    - `kernel/gpu/GpuPowerProbe.cpp`：GPU DCVS 默认下限由 `550 MHz (bw=2)` 降至 `220 MHz (bw=1)`，触摸/唤醒升频改为高效 `550 MHz (bw=2)` / `500 ms`（负载 `>60%` 仍瞬时上探 `680 MHz / bw=4`），空闲轮询退避至 `40 ms`；
    - `kernel/power/XiguaBattery27.cpp` 与 `kernel/usb/vermeer_usb_debug.c`：导出电池温度并降低空闲轮询频率（电池 200 ms、USB 已配置空闲 8–20 ms 且未配置前 5 秒保持 1 ms 不影响枚举）；
    - 真机实测：空闲电池净耗电流从 `-126 ~ -380 mA` 降至 `-45 ~ -89 mA`，连续打开文件/无边记/Safari/设置后峰值温度由 `43.75°C` 降至 `37.65°C` 且空载主动持续降温。
  - **修复内置「文件」App（`com.apple.DocumentsApp`）启动闪退**：
    - 定位根因：根 `SystemOS` `MNT_UNION` 挂载仅在 `statfs64` 中改写了 `f_fsid`，未补齐 `MNT_ROOTFS` 标志，且 `getattrlist`/`stat` 仍返回原 `disk2s1` 的 `f_fsid`/`st_dev`，导致 `DesktopServicesPriv` 调用 `CFURLCreateFileReferenceURL(file:///)` 失败并触发 `TNode::GetNodeFromPath` 空指针解引用（`SIGSEGV @ 0x10`）；
    - 在 XNU VFS 统一了根 union 挂载在 `vfs_get_statfs64`、`getvolattrlist`/`attr_pack_common`/`attr_pack_common_extended` 与 `vn_stat_noauth` 中的 `f_fsid`/`st_dev`/`MNT_ROOTFS`，并在 `vnode_getfromid` 增加从被覆盖根卷向上查询覆盖 union 卷的一次性回退；实机「文件」App 已可稳定打开并渲染「我的 iPhone」与底栏视图（0 崩溃）。
  - **修复 App 切换器卡片全白（`SplashBoard` 0 字节快照 / 非 `MNT_CPROTECT` 数据保护兼容）**：在 XNU VFS 层对未启用 `MNT_CPROTECT` 的挂载点做窄范围兼容（`open_dprotected_np` 创建路径剥离 `va_dataprotect_class`、`F_GET/SETPROTECTIONCLASS` 返回 `PROTECTION_CLASS_D`/`0`、`setattrlist` 忽略不支持的保护类设置），将 `apfs_is_valid_class` `EINVAL` 拒绝归零，实机恢复 Safari、设置、时钟、音乐等 `1240×2772` 全分辨率 `SplashBoard` 快照落盘与多任务切换器渲染；
  - **修复无边记白屏卡死（`fairplayd` / `IOAESAccelerator`）**：在 `kernel/security/NativeAES.cpp` 为标准 `IOAESAccelerator` 密钥选择器（如 `0x899`）增加基于设备本地软件 AKS 标识派生的软件密钥（不涉及任何 Apple 专有密钥）及 AES-ECB / AES-CTR / 可空 IV 支持（同时保留早期开机 KAT 校验语义不变），彻底消除 `fairplayd.H2` `FairPlayCryptoUtilities.cpp:233` `-22` 断言循环崩溃，解决“无边记”主线程同步 IPC 等待 `fairplayd` 导致的 10 秒白屏 watchdog 终止；
  - **修复不显示充电图标**：在 `kernel/power/AdspProbe.cpp` 恢复 ADSP 就绪前的 `xigua27_charger_prepare()` 注册以打通 `PMIC_RTR_ADSP_APPS` GLINK 通道，并在 `kernel/power/XiguaBattery27.cpp` 以外部电源在线与充电状态驱动 `IsCharging`（兼顾 500 mA USB 连接净放电场景），锁屏、主屏、控制中心及应用状态栏均可实时稳定显示充电闪电标志；
  - 同步 ColorOS 17 更新后的 `/dev/block/sde`（LUN 4）GPT 指纹校验并通过 Stage 2/Stage 5 实机基带准入，恢复双卡 5G NR SA 驻网（`NR_RSRP=-70..-80 dBm`、满格信号、IPA `pipes=4 ctrl=12/12`、AP-IMS `status=1`）；
  - 显示/GPU 双环无锁围栏同步（`both_rings=1`，跨全部进程跟踪 Ring 0 与 Ring 1）与 64 页物理段缓存维护前导 `dsb sy` 屏障，消除桌面、今日视图、地图与聚焦搜索模糊层的画面闪烁；
  - GPU 侧启用 SMMU `walk=1`、无锁 `BoImport`/`BoFree`、去重 `acquireImported` 与 8 档硬件表 GPU DCVS（550–680 MHz，触摸保持 3000 ms）；
  - CPU/L3 侧将 Cortex-X3 超大核（3.19 GHz）提升至逻辑 `cpu3`（Edge 调度器优先选取的首个性能核），配合 EPSS 满频与 1804 MHz L3；
  - 存储侧启用 `isssd=1`、IO 一致性 8 槽并行 UFS 读取、8×256 KiB 无锁回弹缓冲池与 WriteBooster（APFS `tx_flush` `owait` P95 降至 ~4.69–5.17 ms）。
- **系统集成与离线基带修复**：修复根 `SystemOS` `MNT_UNION` `getdirentries64` EOF 截断问题，恢复“设置”全部图标渲染与 `CoreImage` 运行时；ADT 根部补充标准 `SysCfg` 标识属性；修复 Stage 5 断开 USB CDC 后的离线基带启动阻塞。

构建版本、上游修订与产物 SHA-256 保存在 [mainline.json](mainline.json)。

## 板载硬件适配状态

以下状态限于 xigua 的 iOS 27.0.1（24A446）适配。表中注明了选定主线实测、同版本早期镜像实测和待验证的范围。

| 硬件 | 当前状态 | 待验证 |
| --- | --- | --- |
| 启动、CPU 与内存 | 主线实机可进入 iOS 并正常返回 Android（3/3 稳定 root 采样，0 panic）。8 核 8 GiB 内存，Cortex-X3 Prime（3.19 GHz）位于逻辑 `cpu3`，EPSS 满频与 1804 MHz L3 已实机验证。 | 整机 24 GiB 内存映射、长时间稳定性与系统休眠。 |
| UFS 与 APFS | 主线实机验证 128 GiB UFS ROM 启动、APFS Data 读写与检查点持久有效；IO 一致性 8 槽并行读（`mask=0x15554`）、`isssd=1`、8×256 KiB 缓冲池与 WriteBooster 已实机运行。 | 意外断电恢复与长期持久性。 |
| 屏幕与 Adreno 740 | 主线实机验证 120 Hz DPU 翻页、Route 3 零 Vulkan NativeMetal（`UniXNU/NativeMetal 2077`）渲染、锁屏 3D 壁纸、主屏全部图标、天气/日历/地图/备忘录/股市小组件与 Spotlight 实时高斯模糊正常显示（866 次翻页，`liveMiB=30 MiB`，31 个 Metal 进程 0 驱动报错，0 故障/挂起）。 | 重载 3D 场景持续高帧率、亮度调节与完整图形兼容性。 |
| 触摸与按键 | Synaptics S3910 物理触摸、底边返回主屏、PDC 中断，以及实体电源键、音量加（PMK8550 SID0 PON RESIN）与音量减（PM8550 SID1 GPIO6）均已通过同版本主线实机验证。 | 触摸延迟微调、边缘覆盖与长按组合键场景。 |
| WCN7850 Wi-Fi | 主线实机确认 `en0` 正常发布；同版本实机已验证 2.4 GHz / 5 GHz WPA2 连接、频段切换、重启后自动加入与 Safari 联网（含 5G SA 共存）。 | 热点、其他安全模式及休眠后重连。 |
| 蜂窝与双 SIM | 主线实机确认双卡 5G SA 驻网（`sub=0/1 NR=2/0`）并修复离线 USB 启动阻塞；同版本实机已验证双卡 AP-IMS 5G SA VoNR 通话、IMS 短信收发、IPv4/IPv6 数据与默认数据卡热切换。 | 更多运营商、其他网络制式与长期驻网。 |
| 音频 | 纯内核 `IOAudio2Device` 非侵入式适配（零用户态 `ShengAudio.pdev`），具备 4096 帧精确 16 KiB 环形缓冲、3 周期平滑 ZTS 收敛、ADSP DMA 锁相时钟与 2.5 s 功放热保持。同版本实机已验证连续扬声器铃声、双卡 VoNR 听筒/免提/物理麦克风及全量 `oslog` 零过载/零时钟重锚。 | 外部音频设备与更多第三方应用兼容性。 |
| 振动反馈 | 纯内核 `IOAudio2Device` `Actuator` 端点（Clock Domain 1）+ 缓存 SPMI 总线直驱 PM8550B HAP525（零用户态 `XiguaHaptics.pdev`）。同版本实机已验证即时键盘与系统触感、`fault=0/0` 及 `oslog` 零时钟域/过载报错。 | 更多系统与应用触感波形的实机覆盖。 |
| 蓝牙 | 主线实机确认 `bluetoothd` 准入与共享 SMMU 路径正常；同版本实机已验证系统设置搜索、数字配对及重启后复用配对重连。 | 选定主线镜像的完整配对复测、蓝牙音频、BLE 与更多外设。 |
| 电池与充电 | BQ28Z610 系列电量计与 ADSP `PMIC_RTR_ADSP_APPS` GLINK 充电遥测已接入并在主线实机验证（`online=1 vbus_uv=4889000 external=1 charging=1 errors=0 timeouts=0`），锁屏、主屏、控制中心及应用状态栏均可实时稳定显示充电标志。 | 全电量范围、快充、温控与完整充电策略。 |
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
  - `kernel/power/`：ADSP PMIC GLINK 充电通道初始化（`AdspProbe.cpp`）与电池/外部供电充电状态上报（`XiguaBattery27.cpp`）；
  - `kernel/security/`：`IOAESAccelerator` 本地 AKS 派生软件密钥及 AES-CBC/ECB/CTR 引擎（`NativeAES.cpp`、`OriginalAESABI.h`）；
  - `kernel/ufs/`：IO 一致性 8 槽并行 UFS 读取、WriteBooster、无锁缓冲池与块设备；
  - `kernel/usb/`：Stage 5 离线基带启动修复与 USB CDC 调试通道。
- [patches/gpu-frontend/](patches/gpu-frontend/)：**当前仅存的用户态适配补丁**——面向 [`UniXNU/NativeMetal`](https://github.com/UniXNU/NativeMetal) `2077` 分支（`d339595`）的 xigua iOS 27 增量补丁（`native-metal-xigua-ios27.patch`）及 arm64e LLVM IR PAC 认证工具（`xigua_rust_arm64e.cpp`），构建单一零 Vulkan `NativeAdrenoMetal.bundle` 以独立只读 GPU addon 挂载加载，不改动任何 Apple 原装用户态文件。
- [mainline.json](mainline.json)：上游修订、硬件配置参数与选定主线构建产物的 SHA-256。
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

重打包生成的启动 nonce 和 UTC 时间会改变镜像哈希。选定主线镜像对应清单中的 `artifacts.boot_image`。
