# UniXNU 设备适配 · 一加 Ace 2 Pro

本仓库是 UniXNU 的 `xigua` 设备适配仓库，面向一加 Ace 2 Pro（PJA110 / OP5943L1，Qualcomm SM8550）。这里维护板级配置和适配源码。其他机型的适配由各自的设备仓库维护，可从 UniXNU 的设备列表查找。 [UniXNU 主项目](https://github.com/UniXNU/UniXNU) · [设备列表](https://unixnu.com/devices/) · [SM8550 公共支持](https://github.com/UniXNU/UniXNU-sm8550-common)

## 当前主线

2026-11-22 选定的主线为 **iOS 27.0.1（24A446）Stage 5**，使用 arm64e、16 KiB CPU 页、8 核和 8 GiB 内存。该镜像已在实机上完成双卡 VoNR 通话、听筒与免提验证，并正常返回 Android。构建版本、SHA-256 和本次真机记录的镜像对应关系保存在 [mainline.json](mainline.json)。

## 板载硬件适配状态

以下状态限于 xigua 的 iOS 27.0.1 适配。表中注明了选定主线实测、同版本早期镜像实测和待验证的范围。

| 硬件 | 当前状态 | 待验证 |
| --- | --- | --- |
| 启动、CPU 与内存 | 主线实机可进入 iOS，测试结束后正常返回 Android。使用 8 核、8 GiB 内存。 | 整机内存映射、长时间稳定性和系统休眠。 |
| UFS 与 APFS | 同版本实机确认可从 128 GiB UFS ROM 启动，APFS Data 可读写，重启后检查点仍有效。 | 意外断电恢复和长期持久性。 |
| 屏幕与 Adreno 740 | 同版本实机已验证 iOS 桌面出画、GPU 渲染和显示翻页。 | 高负载帧率、持续高刷新和完整图形兼容性。 |
| 触摸与按键 | Synaptics S3910 的物理触摸、底边返回主屏和 PDC 中断，以及 PMK8550 电源键，均有同版本实机记录。 | 触摸延迟、边缘覆盖和按键组合。 |
| WCN7850 Wi-Fi | 同版本实机已验证 2.4 GHz 与 5 GHz WPA2 连接、频段切换、重启后自动加入以及 Safari 联网，包含与 5G SA 共存的测试。 | 热点、其他安全模式及休眠后重连。 |
| 蜂窝与双 SIM | 主线实机已验证两张测试 SIM 分别完成 5G SA VoNR 通话。同版本早期镜像还验证了双卡 IMS 短信收发、IPv4/IPv6 数据和默认数据卡切换。 | 其他运营商、网络制式和长期驻网。 |
| 音频 | 主线实机已验证双卡通话的听筒、免提和物理麦克风。同版本早期镜像也验证了语音备忘录录音和扬声器回放。 | 各应用及外部音频设备的完整兼容性。 |
| 蓝牙 | 同版本实机已验证系统设置中的搜索、数字配对及重启后复用配对重连。 | 选定主线镜像的完整配对复测、蓝牙音频、BLE 和更多外设。 |
| 振动反馈 | 同版本早期 Stage 5 镜像已确认振动服务就绪。 | 不同系统和应用触感效果的实机覆盖。 |
| 电池与充电 | BQ28Z610 系列电量计和充电遥测已接入。早期实机使用墙充测得正向电池电流，iOS 同时报告充电。 | 全电量范围、快充、温控和完整充电策略。 |
| USB | 同版本实机已验证 USB CDC 实时调试通道。 | 断线重连、panic 期间传输及其他 USB 功能。 |
| 相机、指纹与其他外设 | 相机、指纹识别及 Touch ID、GNSS、NFC 和其他传感器均未列入当前主线的已验证功能。 | 补齐端到端实机测试。 |

## 仓库内容与构建

- [board/](board/) 包含板级配置、构建选项和收录的板载驱动源码。
- `overrides/audio/`、`overrides/owner/` 和 `overrides/wds-bridge/` 收录内核侧的音频、基带与双卡适配源码。 [适配源码](overrides/)
- `overrides/audio-hal/source/` 收录 UniXNU 自行实现的 CoreAudio 用户态插件源码。主线将它构建为独立的 `ShengAudio.pdev`，通过只读 HAL 挂载供系统音频服务加载。主线保留 Apple 原装用户态文件和封印系统卷。 [音频插件源码](overrides/audio-hal/source/)
- [mainline.json](mainline.json) 保存上游修订、构建输入与产物的 SHA-256，以及主机重打包和真机验证记录。
- 适用的许可证见 [LICENSE](LICENSE) 与 [ShengUfs 许可证](LICENSES/ShengUfs.txt)。各源码文件保留其 SPDX 标记。

完整重建需要原有私有构建树、匹配的工具链与源码，以及自行准备的 Apple 系统输入和厂商固件。系统镜像、内核二进制、固件、签名材料及设备原始日志均保存在 Git 之外。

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

重打包生成的启动 nonce 和 UTC 时间会改变镜像哈希。选定真机镜像对应清单中的 `device_verification.image_sha256`，同一内核的主机重打包记录见 `host_repack`。
