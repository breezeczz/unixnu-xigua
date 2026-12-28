# UniXNU 设备适配 · 一加 Ace 2 Pro

本仓库是 UniXNU 的 `xigua` 设备适配仓库，面向一加 Ace 2 Pro（PJA110 / OP5943L1，Qualcomm SM8550）。这里维护板级配置、纯内核侧适配源码，以及极少量面向 UniXNU 自研 GPU 前端插件的补丁。其他机型的适配由各自的设备仓库维护，可从 UniXNU 的设备列表查找。 [UniXNU 主项目](https://github.com/UniXNU/UniXNU) · [设备列表](https://unixnu.com/devices/) · [SM8550 公共支持](https://github.com/UniXNU/UniXNU-sm8550-common)

## 当前主线

2026-12-06 选定的主线为 **iOS 27.0.1（24A446）Stage 5 · Route 3 Zero-Vulkan NativeMetal + 运营商名称/极速 Wi-Fi 扫描/电源键单按秒亮屏根因修复 + 跨重启 LaunchServices/IconServices 缓存持久化 + 120 Hz 桌面/应用启动流畅度修复 + 原生三摄与闪光灯**（内核 `e6baec9c`，`NativeAdrenoMetal` CDHash `afc6bebe`），使用 arm64e、16 KiB CPU 页、8 核和 8 GiB 内存，完全保留 Apple 原装 OS / SystemOS / Data 镜像与封印系统卷（零 Apple 用户态修改）。

- **根治状态栏/锁屏不显示运营商名称、Wi-Fi 扫描慢与锁屏后电源键亮屏不灵敏**：
  - **状态栏运营商名称显示（`kernel/modem/wds-bridge/baseband/`）**：修复 `coachz_bb_data.h` 中仅插卡槽 2（`s0=0, s1=1`）时遗漏 `CBD TLV 0x4f`（`CBD_PROVISIONED`）的缺陷，并在 `CommCenterNasState.inc` 完整保留 AP-IMS 路由的同时恢复 `QMI_NAS_GET_PLMN_NAME (0x0044)` 主动查询与 `0x0040` 运营商名称指示转发；实机验证锁屏与状态栏左上角稳定显示 **`中国电信`** + 4 格 `5G`；
  - **Wi-Fi 扫描提速 5–70 倍（`kernel/wifi/`、`patches/wifi/ath12k-fast-scan-no-11d.patch`）**：一方面解析 `apple80211_scan_request` 信道列表并新增 `nw_wifi_scan_channels()` 实现按需信道扫描与自适应驻留（`active=30 ms`、`passive=105 ms`、`CONSERVATIVE`），另一方面定位并消除 `ath12k` 每次未连接扫描创建/销毁临时 scan vdev 重复触发 `WMI_11D_SCAN_START_CMDID` 导致的 **4.88 s 固定全频段固件扫描阻塞**；实机验证单信道扫描由 `4,921 ms` 降至 **`68–72 ms`（~70×）**、25 信道 5 GHz 扫描降至 **`883–894 ms`（~6.5×）**、38 信道全频段扫描降至 **`1,347–1,357 ms`（~5×）**；持久化 UFS-Data AKS 保持生效，重输一次 Wi-Fi 密码后即可跨重启持久自动连接；
  - **锁屏后电源键单按瞬时亮屏（`kernel/hid/NativeHidInput.cpp`、`kernel/hid/XiguaTouchStartup27.cpp`）**：根因在于原 HID 报告描述符将实体电源/音量键放在启动键盘顶层集合（`UsagePage=0x01 / Usage=0x06`）且 `Product` 名称不匹配，导致 DriverKit `AppleUserHIDEventDriver` 接管并被 `backboardd` 划归 `BKKeyboardHIDEventProcessor` 外部键盘处理，单次 `0x0c / 0x30` 亮屏事件被吞并；现改为标准内置 **Consumer Control 顶层集合（`UsagePage=0x0C / Usage=0x01`）**，高优先级匹配内核态 `IOHIDEventDriver`（`IOProbeScore=50000`，零 DriverKit 延迟）并启用 8 ms 零宽限 SPMI 轮询与首采样即触发；实机静置锁屏 10 秒后验证 **单次按键 `0.53 s` 锁屏、单次按键 `0.02 s`（20 ms）亮屏**（`locked=True woke=True`）。

- **根治每次开机图标加载慢与 `com.apple.IconsCache` 失效（[bindfs-stable-fsid-uuid-and-ls-store-persist.patch](patches/xnu/bindfs-stable-fsid-uuid-and-ls-store-persist.patch)）**：
  - 根因：`bsd/miscfs/bindfs/bind_vfsops.c` 此前通过全局递增 `vfs_getnewfsid` 分配易变 `f_fsid` 且未实现 `ATTR_VOL_UUID`，一旦其他只读 overlay 数量变化导致 `/private/preboot/Cryptexes/OS/System` 的 `f_fsid` 偏移，复用旧 `.csstore` 会令 Safari WebKit 扩展查询报 `-10814`；为此旧补丁每逢开机无条件删除两份 LaunchServices `.csstore`（`ls=2`），而 `IconServices` 通过 `lsDatabaseUUID` 校验 `com.apple.IconsCache`，导致每次开机全部桌面与设置图标缓存 100% 失效并在 GPU 上重绘；
  - 根因修复：为启动期 `bindfs` 挂载点按 `f_mntonname` 分配确定性 `f_fsid` 与持久化 RFC-4122 `ATTR_VOL_UUID`，并在 `kern_exec.c` `native_ls_store_drop()` 恢复 `ls-store-rebuilt-3` 跨重启复用（保留 Stage 2 非 AppCryptex 自愈与 `x27-ls-refresh=1` 强制重建开关）；
  - 实机连续启动验证（`ls=-2`）：开机 90 s 内 GPU 作业数由 `2,206` 降至 **`645`（`-70.8%`）**、BO 导入由 `965` 降至 **`255`（`-73.6%`）**、`t=60s` 耗时 `> 8 ms` 作业由 `39` 降至 **`5`（`-87.2%`）**、启动阶段最长围栏等待由 `163.4 ms` 降至 **`9.0 ms`（`-94.5%`）**，解锁瞬间主屏与设置全部图标即刻呈现，且 Safari 正常拉起 `WebKit.GPU` 扩展（`0` `-10814` 回归）。

- **iOS 27 桌面动画与应用启动卡顿根因修复（真机 7 轮 `--perf-bench` 实测验证）**：
  - **彻底根除 GPU 抢占切换挂起（`[adreno recovery] hang #1 reason=2`，原引发 `1.55 s` 冻结）**：定位到 outgoing ring 在 `RPTR == WPTR` 停泊瞬间写 `CP_CONTEXT_SWITCH_CNTL = 0x341` 会让 Adreno 740 SQE 漏采 `STOP` 上升沿；在 `NativeAdrenoPreempt::rearm()` 中清零 `PreemptCntl` 并重写 `SMMU_INFO`/`RESTORE_ADDR` 后重新产生 `0 -> 0x341` 上升沿配合 `RM6_DIRECT_RENDER` + `CP_CONTEXT_SWITCH_YIELD` 轻推，实测 `412/412` 次抢占 100% 完成、`0` GPU hang、`0` 冻结；
  - **消除前台 App Ring 1 饥饿停顿**：将 `sheng-gpu-preempt` 默认值由 `2` 调整为 `1`，使前台交互应用（`SpringBoard`/设置/照片/Safari/备忘录，`priority=1`）与 `backboardd` 共享 Ring 0 及时调度，仅后台任务（`priority=2/3`）留在 Ring 1，设置冷启动/滚动 `f>=8ms` 从 `+67` 骤降至 `+15`（`-77.6%`）；
  - **消除 `backboardd` 52 GB 显示交换链刷缓存风暴与 Method 19 清单溢出**：新增 Method 21 `SubmitManifestFlex`（支持 160 条访问记录，`backboardd` 精确范围命中 `100%`，Submit `dc civac` 从 `59.88 GB` 降至 `1.14 GB`），并在 `NativeAdrenoVm`/`NativeAdrenoMemory` 中通过 XNU 批量 `pmap_batch_set_cache_attributes` 将 `backboardd` 纯 GPU 写显示交换链提升为 `VM_WIMG_WCOMB`（与 iPadOS 27 `sheng` 一致，卸载前恢复默认属性），将 `WorkComplete` `dc civac` 从 **`52.17 GB` 降至 `0.33 GB`（`-99.4%`）**、总刷缓存耗时从 **`1,593 ms` 降至 `82 ms`（`-94.9%`）**、单次最大 `g.lock` 停顿由 `6.15 ms` 降至 `1.14 ms`；
  - **消除小纹理/事件 BO 锁竞争、Pre-VSC 多 tile 重放与 DVFS 响应迟滞**：在 [`breezeczz/NativeMetal`](https://github.com/breezeczz/NativeMetal)（`fca69623`）中为 `<= 64 KiB` 线性 2D 纹理与 `MTLEvent`/`MTLSharedEvent` 恢复 256 KiB slab 子分配、大尺寸共享渲染目标 IOSurface 默认启用写合并、Adreno 740 1× 非深度/非 FB-fetch 多 tile pass 默认走 SYSMEM + 3 MiB CCU（硬件 GPU 耗时 `> 8 ms` 作业降至 `480`，`mWait` 降至 `11 ms`）；同步恢复内核无锁 `BoFree`/`BoImport`、`contigKiB=16`、CPU/GPU 12/8 ms 快速升频与 `41.5/44.5/47.5°C` 柔和温控阈值（避免 USB 充电 `39°C` 提前降频）。
- **上游 `UniXNU`（`f383c9fa`）、`Adreno740`（`a8a41de8`）与 `NativeMetal`（`b17c4b77` -> `breezeczz/NativeMetal @ fca69623`）同步**：
  - 构建单一扁平 arm64e iOS 27 插件 `NativeAdrenoMetal.bundle`（14.4 MB，5 文件只读 addon，单 CDHash `afc6bebe`，**零 Vulkan / 零 `m2v` / 0 `blr` / 0 `xpaci`**，通过 529 个 24A446 运行时符号导入审计）；
  - 完整保留 xigua iOS 27 专属适配（`MercuryPoster` 动态壁纸、`iconservicesagent` 桌面图标、`CoreImage` / 天气小组件、液态玻璃 Dock 与控制中心），实机解码帧确认全场景清晰渲染，全周期 `0` GPU 渲染报错；
- **原生 SM8550 三摄（后置主摄/超广角 + 前置）与 PM8550 闪光灯/手电筒**：
  - 内核态 `kernel/camera/` 实现 SM8550 Titan 780 CCI / CSIPHY / CSID / VFE-RDI / CPAS / 共享 16-lease APPS SMMU 驱动与 `AppleCamera` IOService，支持后置 1x 主摄（Sony IMX890）、后置 0.5x 超广角（Sony IMX355）、前置摄像头（Samsung S5K3P9）及快速焦段/前后摄切换；
  - 集成 PM8550 SPMI Flash LED 驱动，支持拍照自动闪光灯频闪（`m=2`）与录像常亮补光/手电筒（`m=1`）；
  - 用户态以独立只读 overlay 挂载 `patches/mediacapture/` 构建的 `ISP.mediacapture`（CDHash `b77b4b82`，220 KiB FigCapture provider），支持原装相机 App 预览、1x/0.5x/2x 变焦、拍照、前后摄录像与相册落盘。
- **此前 2026-12-03 主线特性全部保留**：
- **纯内核音频与触感栈（零用户态音频/触感插件）**：已将板级无关的纯内核 `IOAudio2Device` 驱动抽离为独立社区仓库 [`breezeczz/NativeIOA2Audio`](https://github.com/breezeczz/NativeIOA2Audio)（以 submodule 挂在 `drivers/NativeIOA2Audio`），向原装 `IOAudio2Family` / `audiomxd` 发布 `Speaker`、`Receiver`、`HPMic` 与可选 `Actuator` 端点，彻底移除了旧版用户态 `ShengAudio.pdev` 与 `XiguaHaptics.pdev`；`xigua` 板级策略（`x27-hap`、19.2 MHz ZTS slew）及 PM8550B HAP525 线性马达 SPMI 直驱保留在本仓库 `kernel/audio/` 中并通过薄适配层接入。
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
| 屏幕与 Adreno 740 | 主线实机验证 120 Hz DPU 翻页、上游 `Adreno740`（`a8a41de8`）Method 19 `SubmitManifest` + 只读共享状态页、Route 3 零 Vulkan NativeMetal（`UniXNU/NativeMetal 2077 @ b17c4b77`）渲染、锁屏动态壁纸、主屏第 1/2 页全部图标、天气/日历小组件与液态玻璃 Dock 正常显示，且实测抢占恢复后双环围栏无冻结（0 驱动报错，0 SMMU fault）。 | 重载 3D 场景持续高帧率、亮度调节与完整图形兼容性。 |
| 触摸与按键 | Synaptics S3910 物理触摸、底边返回主屏、PDC 中断，以及实体电源键、音量加（PMK8550 SID0 PON RESIN）与音量减（PM8550 SID1 GPIO6）均已通过同版本主线实机验证。 | 触摸延迟微调、边缘覆盖与长按组合键场景。 |
| WCN7850 Wi-Fi | 主线实机确认 `en0` 正常发布；同版本实机已验证 2.4 GHz / 5 GHz WPA2 连接、频段切换、重启后自动加入与 Safari 联网（含 5G SA 共存）。 | 热点、其他安全模式及休眠后重连。 |
| 蜂窝与双 SIM | 主线实机确认双卡 5G SA 驻网（`sub=0/1 NR=2/0`）并修复离线 USB 启动阻塞；同版本实机已验证双卡 AP-IMS 5G SA VoNR 通话、IMS 短信收发、IPv4/IPv6 数据与默认数据卡热切换。 | 更多运营商、其他网络制式与长期驻网。 |
| 音频 | 纯内核 `IOAudio2Device` 非侵入式适配（零用户态 `ShengAudio.pdev`），具备 4096 帧精确 16 KiB 环形缓冲、3 周期平滑 ZTS 收敛、ADSP DMA 锁相时钟与 2.5 s 功放热保持。同版本实机已验证连续扬声器铃声、双卡 VoNR 听筒/免提/物理麦克风及全量 `oslog` 零过载/零时钟重锚。 | 外部音频设备与更多第三方应用兼容性。 |
| 振动反馈 | 纯内核 `IOAudio2Device` `Actuator` 端点（Clock Domain 1）+ 缓存 SPMI 总线直驱 PM8550B HAP525（零用户态 `XiguaHaptics.pdev`）。同版本实机已验证即时键盘与系统触感、`fault=0/0` 及 `oslog` 零时钟域/过载报错。 | 更多系统与应用触感波形的实机覆盖。 |
| 蓝牙 | 主线实机确认 `bluetoothd` 准入与共享 SMMU 路径正常；同版本实机已验证系统设置搜索、数字配对及重启后复用配对重连。 | 选定主线镜像的完整配对复测、蓝牙音频、BLE 与更多外设。 |
| 电池与充电 | BQ28Z610 系列电量计与 ADSP `PMIC_RTR_ADSP_APPS` GLINK 充电遥测已接入并在主线实机验证（`online=1 vbus_uv=4889000 external=1 charging=1 errors=0 timeouts=0`），锁屏、主屏、控制中心及应用状态栏均可实时稳定显示充电标志。 | 全电量范围、快充、温控与完整充电策略。 |
| USB | 主线实机已验证 USB CDC 实时调试通道，且 Stage 5 正常启动不再依赖主机 CDC DTR。 | 物理断线重连、panic 期间传输及其他 USB 功能。 |
| 相机与闪光灯 | 主线实机验证后置主摄（IMX890 1x）、后置超广角（IMX355 0.5x）、前置（S5K3P9）预览、拍照、录像、相册落盘与快速切换，以及 PM8550 拍照闪光灯频闪与录像常亮补光。 | OIS/AF 闭环自动对焦、HDR/人像/慢动作与更高帧率录像。 |
| 指纹与其他外设 | 指纹识别及 Touch ID、GNSS、NFC 与其他传感器均未列入当前主线的已验证功能。 | 补齐端到端实机验证。 |

## 仓库目录结构

早期的 `overrides/` 目录曾同时包含用户态音频 HAL 插件（`audio-hal`）与内核覆盖代码。随着音频和线性马达均迁移至纯内核 `IOAudio2Device` 实现、原装用户态保持零修改，本仓库已将目录结构调整为按运行态清晰划分：

- [board/](board/)：板级配置（`board.toml`、`feeds.toml`、`configs/xigua_ios27_16k_defconfig`）及基础板载驱动源码。本地设备专属的 APFS Data 卷 UUID 已留作占位符，由本地构建配置提供。
- [kernel/](kernel/)：**全部纯内核侧适配源码**（替代原 `overrides/`，不含任何用户态代码）：
  - `kernel/audio/`：薄板级适配层（`XiguaIOA2Audio.h/.cpp`，对接 `drivers/NativeIOA2Audio` 子模块并解析 `x27-hap`）、PM8550B HAP525 触感、ADSP PCM 与语音路由；
  - `kernel/camera/`：SM8550 Titan 780 三摄（IMX890 / IMX355 / S5K3P9）、PM8550 闪光灯/手电筒、16-lease 共享 APPS SMMU 与 `AppleCamera` IOService；
  - `kernel/display/`：DPU 双环无闪烁与中断驱动 GPU 围栏唤醒（`NativeLegacyDisplay.cpp`）；
  - `kernel/gpu/`：Adreno 740 16 KiB KMD 适配（同步至上游 `a8a41de8` + 双环恢复围栏修复）、8 档 GPU DCVS 与 SM8550 EPSS CPU/L3 调频；
  - `kernel/hid/`：PMK8550/PM8550 实体电源键与音量键及 HID 输入；
  - `kernel/modem/`：MPSS/GLINK/IMSDCM 内核侧 owner 与双卡 AP-IMS `wds-bridge`；
  - `kernel/power/`：ADSP PMIC GLINK 充电通道初始化（`AdspProbe.cpp`）与电池/外部供电充电状态上报（`XiguaBattery27.cpp`）；
  - `kernel/security/`：`IOAESAccelerator` 本地 AKS 派生软件密钥及 AES-CBC/ECB/CTR 引擎（`NativeAES.cpp`、`OriginalAESABI.h`）；
  - `kernel/ufs/`：IO 一致性 8 槽并行 UFS 读取、WriteBooster、无锁缓冲池与块设备；
  - `kernel/usb/`：Stage 5 离线基带启动修复与 USB CDC 调试通道；
  - `kernel/wifi/`：`en0` `apple80211` 信道列表解析与 `nw_wifi_scan_channels()` 按需扫描（`XiguaWifiNet27.cpp`、`nw_abi.h`、`nw_sta.c`）。
- [drivers/NativeIOA2Audio](drivers/NativeIOA2Audio)：独立社区驱动 [`breezeczz/NativeIOA2Audio`](https://github.com/breezeczz/NativeIOA2Audio) 子模块（纯内核 `IOAudio2Device` 驱动与 `24A446` 绑定）。
- [patches/gpu-frontend/](patches/gpu-frontend/)：面向 [`UniXNU/NativeMetal`](https://github.com/UniXNU/NativeMetal) `2077` 分支（`b17c4b77`）的 xigua iOS 27 增量补丁（`native-metal-xigua-ios27.patch`）及 arm64e LLVM IR PAC 认证工具（`xigua_rust_arm64e.cpp`），构建单一零 Vulkan `NativeAdrenoMetal.bundle` 以独立只读 GPU addon 挂载加载。
- [patches/mediacapture/](patches/mediacapture/)：独立只读挂载的 `ISP.mediacapture` FigCapture provider 插件源码（连接 `AppleCamera` 内核驱动与原装相机 App，不改动任何 Apple 原装用户态文件）。
- [patches/wifi/](patches/wifi/)：WCN7850 `ath12k` 极速扫描补丁（`ath12k-fast-scan-no-11d.patch`，禁用每轮扫描重复触发 4.88 s 11D 全频段固件扫描并调优自适应信道驻留）。
- [patches/xnu/](patches/xnu/)：XNU VFS/内核补丁（含 `bindfs-stable-fsid-uuid-and-ls-store-persist.patch` 确定性 `bindfs` `f_fsid`/`ATTR_VOL_UUID` 与跨重启 `.csstore` 持久化修复）。
- [mainline.json](mainline.json)：上游修订、硬件配置参数与选定主线构建产物的 SHA-256。
- 许可证见 [LICENSE](LICENSE)（**源码可见协议 `NC-NR-MITNC-1.0`：仅限个人非商业学习与测试，禁止商用、禁止分发/再发布、禁止 Anthropic / Claude 及相关抓取/训练/服务使用**）及 [LICENSES/](LICENSES/)（保留上游 `UniXNU` `BSD-2-Clause-Patent`、`ShengUfs`、`NativeAdreno` MIT 与 `NativeMetal` MIT 原许可声明）。各源码文件保留其 SPDX 标记。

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
