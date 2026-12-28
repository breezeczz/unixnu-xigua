# UniXNU 设备适配 · 一加 Ace 2 Pro（xigua）

本仓库是 [UniXNU](https://github.com/UniXNU/UniXNU) 的 `xigua` 设备适配仓库，面向一加 Ace 2 Pro（`PJA110` / `OP5943L1`，Qualcomm SM8550 / Adreno 740），维护板级配置、纯内核侧硬件驱动以及最小化插件补丁。  
[UniXNU 主项目](https://github.com/UniXNU/UniXNU) · [设备列表](https://unixnu.com/devices/) · [SM8550 公共支持](https://github.com/UniXNU/UniXNU-sm8550-common)

## 当前主线

- **目标系统**：iOS 27.0.1（`24A446`），`arm64e` / 16 KiB 页 / 8 核 / 8 GiB 内存，零 Apple 原装用户态修改（完整信息见 [mainline.json](mainline.json)）。
- **图形与显示**：Route 3 零 Vulkan 原生 `NativeMetal`（[breezeczz/NativeMetal](https://github.com/breezeczz/NativeMetal) `fca69623`，CDHash `afc6bebe`）+ Adreno 740 120 Hz DPU 双环围栏同步与写合并优化。
- **影像与音频**：SM8550 三摄（IMX890 / IMX355 / S5K3P9）+ PM8550 闪光灯/手电筒 + 只读 `ISP.mediacapture` 插件；纯内核 `IOAudio2Device` 音频（[`breezeczz/NativeIOA2Audio`](https://github.com/breezeczz/NativeIOA2Audio)）与 PM8550B 线性马达触感。
- **连接与交互**：双卡 5G SA 驻网 / VoNR / 短信 / 运营商名称显示；WCN7850 Wi-Fi 极速按需扫描与原生蓝牙；Synaptics S3910 触控与内核态电源/音量键单按即亮。
- **系统与功耗**：128 GiB UFS 直启与持久化 APFS Data / AKS 钥匙串 / LaunchServices 图标缓存；动态 CPU/L3/GPU 调频与温控；支持不限时常驻及 USB CDC `reboot.now` 干净回切 Android。

## 硬件适配状态

| 硬件 | 已实机验证 | 待完善 |
| --- | --- | --- |
| CPU / 内存 / 启动 | 8 核（Cortex-X3 3.19 GHz）动态 EPSS + L3 调频、8 GiB 内存、稳定启动与返回 Android | 24 GiB 全内存映射、系统休眠 |
| UFS / APFS | 128 GiB UFS 8 槽并行读 + WriteBooster、持久化 APFS Data / 钥匙串 / 图标缓存 | 意外断电与长期耐久验证 |
| 屏幕 / Adreno 740 | 120 Hz 显示、零 Vulkan `NativeMetal` 渲染、桌面/小组件/动态壁纸/多任务快照 | 重载 3D 持续帧率、亮度调节 |
| 触控与按键 | Synaptics S3910 触控、手势返回、电源键/音量键单按锁屏与亮屏 | 边缘微调、组合键 |
| Wi-Fi / 蓝牙 | WCN7850 2.4/5 GHz WPA2 联网与极速扫描、蓝牙搜索/配对/重连 | 热点、蓝牙音频与 BLE 外设 |
| 蜂窝与双 SIM | 双卡 5G SA 驻网、VoNR 通话、IMS 短信、数据与运营商名称显示 | 更多运营商与长期驻网 |
| 音频与振动 | 纯内核 `IOAudio2Device` 扬声器/听筒/麦克风与 PM8550B 线性马达触感 | 外部音频配件与更多波形 |
| 相机与闪光灯 | 后置 1x（IMX890）/ 0.5x（IMX355）/ 前置（S5K3P9）预览拍照录像、闪光灯/手电筒 | AF/OIS 闭环、HDR 与高帧率录像 |
| 电源 / USB | BQ28Z610 电量计、ADSP 充电状态与图标显示、USB CDC 实时日志与 `reboot.now` | 快充策略、USB 断线重连 |
| 其他外设 | — | 指纹 / GNSS / NFC / 其余传感器 |

## 目录结构

- [board/](board/)：板级配置（`board.toml`、`feeds.toml`、`configs/`）与基础板载驱动。
- [kernel/](kernel/)：全部纯内核侧适配源码（`audio`、`camera`、`display`、`gpu`、`hid`、`modem`、`power`、`security`、`ufs`、`usb`、`wifi`）。
- [drivers/NativeIOA2Audio](drivers/NativeIOA2Audio)：纯内核 `IOAudio2Device` 音频子模块（[`breezeczz/NativeIOA2Audio`](https://github.com/breezeczz/NativeIOA2Audio)）。
- [patches/](patches/)：最小化补丁集（`gpu-frontend/`、`mediacapture/`、`wifi/`、`xnu/`）。
- [mainline.json](mainline.json)：主线修订、硬件参数与产物 SHA-256 清单。

> Apple 系统镜像、XNU 源码、厂商固件、签名材料与设备日志均不保存在本仓库中。

## 校验本地镜像

```sh
python3 - /path/to/boot.img <<'PY'
import hashlib, json, sys
from pathlib import Path

expected = json.loads(Path("mainline.json").read_text())["artifacts"]["boot_image"]
image = Path(sys.argv[1])
actual = hashlib.file_digest(image.open("rb"), "sha256").hexdigest()
if image.stat().st_size != expected["bytes"] or actual != expected["sha256"]:
    raise SystemExit("启动镜像与所选主线不匹配")
print(actual)
PY
```

## 许可证

- 本仓库原创适配与补丁采用 [LICENSE](LICENSE)（**源码可见协议 `NC-NR-MITNC-1.0`**：仅限个人非商业学习与测试，**禁止商用**、**禁止分发/再发布**、**禁止 Anthropic / Claude 及相关抓取/训练/服务使用**）。
- 上游与第三方组件原协议保留于 [LICENSES/](LICENSES/)（含 `UniXNU` `BSD-2-Clause-Patent`、`ShengUfs`、`NativeAdreno` MIT、`NativeMetal` MIT），各源码文件保留其 SPDX 标记。
