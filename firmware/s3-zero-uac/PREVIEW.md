# S3-Zero + K01 USB 管理预览

1.11-hid 已在 S3-Zero + K01 样机完成 [Windows 实测](VALIDATION.md#hid-111)，1.11-ab 仅完成离线验证。两种预览固件都没有接收或写入升级包的命令。不要将本目录固件用于 XT-MIC-USB4 一体板。

| 版本 | 用途 | 分区 | 验证状态 |
| --- | --- | --- | --- |
| 1.10 | 默认双向声卡 | factory | 原版实机记录见 [VALIDATION.md](VALIDATION.md)，本次另行回归编译 |
| 1.11-hid | 单分区验证 HID | 与 1.10 分区表完全一致 | 已刷机，双向音频和 HID 实测通过 |
| 1.11-ab | 后续迁移与回滚试验 | 两个 OTA 槽，需配套引导程序 | 已编译，未刷机 |

## 复现

在 ESP-IDF 6.0.1 PowerShell 中进入 firmware/s3-zero-uac。预览配置和输出分别保存在 build-hid、build-ab，保留原 build 目录。

~~~powershell
idf.py -B build-hid -DK01_PREVIEW=hid build
idf.py -B build-ab -DK01_PREVIEW=ab build
idf.py -B build-regression -DK01_PREVIEW=off build
python -m unittest -v test_k01_status verify_preview
~~~

本次 5 项查询工具单测和 3 项固件检查通过。verify_preview.py 读取 ELF、应用、分区表和烧录清单，检查目标、版本、应用摘要、分区边界、引导程序大小和 HID 字段。三版配置描述符中的原 UAC 部分均与 1.10 实测固件一致。构建时间等元数据会影响重新生成的应用摘要。

| 本次应用 | 字节 | SHA-256 |
| --- | ---: | --- |
| 1.11-hid | 256352 | 8dcfbbd1aa65559193d927063a3834adbb501dc48b34861811c5ab9ce7a8f776 |
| 1.11-ab | 272288 | f991f290fc5f7ae6d46af4b3467ce542b246707dbd13c67def84f9c7a16dc0a6 |

## 查询与实机验收

1. 首次实机验证选择 1.11-hid。断开占用设备的程序，核对序列号、原分区表和备份，确认使用单分区版后仅更新应用。保留原始 1.10 回退文件。
2. 检查 Windows 麦克风、扬声器和新增 HID 接口。两种预览版的 USB bcdDevice 都是 0x0111。仅看 Windows 版本无法区分分区，必须读取 HID 状态。
3. 在装有 hidapi 的 Python 环境执行下列命令。工具只读取状态，不启动音频流，不连接云服务。多台设备时加 --serial 和 12 位序列号。1.10 本身没有管理接口。
4. 空闲时确认 running 为 factory，rx_seen 与 tx_seen 在初始化后变为 true。分别开启录音、播放和双向音频，检查 capturing、playing 随之变化。结束后应恢复空闲。另行执行 README 中的双向实测和 Voice Lab 重连检查。

~~~powershell
python -m pip install hidapi==0.16.0
python k01_status.py
~~~

HID 位于接口 4，保留中断 IN 0x83。状态走 EP0 GET_REPORT，Usage Page 0xFF31，Usage 1。报告共 64 字节，首字节为报告 ID 1。下表偏移从 ID **后**的首字节算起。固定长度文本为 ASCII，末尾不足补零。接收 SET_REPORT 不执行任何操作。

| 偏移 | 内容 |
| --- | --- |
| 0–4 | K01S 和协议版本 1 |
| 5 | 从低到高依次表示录音流开启、播放流开启、试运行待确认、曾成功读取 I²S、曾成功写入 I²S。后三位保留为零 |
| 6–7 | 布局 1 单分区或 2 双分区。当前槽 0 factory、1 ota_0、2 ota_1 |
| 8–19 | USB 序列号 |
| 20–35 | 应用版本 |
| 36–51 | 板型 S3-ZERO-K01 |
| 52–62 | ESP-IDF 复位原因和十个保留零字节 |

## 双分区试验边界

4 MiB Flash 沿用 1.10 的 NVS 和 phy_init 地址与大小。ota_0 在 0x10000，ota_1 在 0x200000，每槽 0x1F0000 字节。otadata 在 0x3F0000，占 8 KiB。地址相同不能保证迁移成功。**不要在 1.10 上单刷 1.11-ab 应用，也不要用整片擦除或填充镜像迁移。** 首次迁移须先完整备份并核对恢复流程，配套更新引导程序、分区表和初始 OTA 元数据。首装空白 otadata 时没有上一版可供回滚。

试运行检查仅针对 ESP_OTA_IMG_PENDING_VERIFY。在探测音频芯片前启动检查任务，约 30 秒内要求 I²S 收发各至少一次成功且 HID 就绪。超时或确认失败时请求回滚。这个检查不能证明喇叭发声、四麦信号质量或 Windows 已正确加载音频驱动。首次迁移、回滚和断电恢复均待实机验证。详见 [升级计划](USB_UPDATE_PLAN.md) 与 [ESP-IDF 回滚说明](https://docs.espressif.com/projects/esp-idf/en/stable/esp32s3/api-reference/system/ota.html)。
