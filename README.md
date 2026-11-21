# xigua 主线构建

一加 Ace 2 Pro（xigua），iOS 27.0.1，构建号 24A446。此快照对应 2026-11-21T16:29:49Z 选定的 Stage 5 版本。目标配置为 arm64e、16 KiB 页、8 核、8 GiB 内存。

| 产物 | SHA-256 |
| --- | --- |
| 选定的 boot.img | `d35cccd88d9c580eba82c51266a468d74f073e4cd104580b2b8f6da5b13b6013` |
| 预链接内核 | `3ba440671b7a3dc4da114d5d10bcdf7c2dbe35d9330c07a2e035366b01fb6673` |
| 原生内核 | `6eb9292252430911170a2d5bd8222abaebcfbc9f1fa1ecc88bb2005ad1296156` |

## 版本内容

`board/` 保存实际构建目录使用的板级配置与部分驱动源码。`overrides/` 保存本次构建中选取的音频、HAL、基带和双卡适配源码。上述源码保留各文件的 SPDX 标记。项目许可证见 `LICENSE`，GPT 读取逻辑引用的 ShengUfs 作者声明与许可证见 `LICENSES/ShengUfs.txt`。

`mainline.json` 记录上游版本、板级补丁与组件输入的 SHA-256，以及主机重打包结果和与选定镜像哈希一致的真机记录。私有工具的哈希用于在原构建环境中查找对应版本。完整重建还依赖私有构建树、工具链、其余源码和自行准备的系统与厂商输入。Git 只保存这些外部材料的标识。

## 核对已有镜像

在快照目录运行以下命令，将最后一个参数换成本地启动镜像的路径。命令同时核对文件大小和 SHA-256，成功时打印哈希，失败时返回非零。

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

在原构建环境重打包会生成新的启动 nonce 和 UTC 时间，镜像哈希随之变化。清单的 `host_repack` 单独记录了同一内核的一次重打包结果。真机验收的镜像以 `device_verification.image_sha256` 为准。
