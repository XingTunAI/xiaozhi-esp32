# XingTunAI K01 双向 USB 声卡

ESP32-S3-Zero（4 MB Flash）与 K01 V1.0 通过同一根 USB 线向 Windows 提供四麦输入及单声道播放。固件版本 1.10，USB 设备版本 0x0110，产品名 XingTunAI Mic Array K01，厂商 XingTunAI。序列号从芯片 MAC 生成。303A:8000 为原型标识，量产需取得正式 VID/PID。

这是独立的 ESP-IDF 声卡项目，有自己的 app_main、配置、依赖和构建目录。它不启动仓库根目录的小智应用，不改变既有 P4 板型、网络协议或分区表。Voice Lab 由 Windows 的 k01_uac_bridge.py 接入，USB 声卡本身无需联网。

| Windows 设备 | 格式 | USB 接口与端点 |
|---|---|---|
| 麦克风 (XingTunAI 4-Mic Array) | 16 kHz，16 位，四路 | AC 0、AS 1，IN 0x81 |
| 扬声器 (XingTunAI K01 Speaker) | 32 kHz，16 位，单声道 | AC 2、AS 3，OUT 0x02，显式反馈 IN 0x82 |

在 Windows「设置 → 系统 → 声音」或播放器中选择扬声器，先从低音量开始。录音和播放分开控制音量和静音。主机共享录音路径可能只暴露两路，四路采集使用 WDM-KS。单喇叭无法提供立体声分离。当前未做声学回声消除，喇叭声音会进入麦克风。

## K01 接线

断电接线。板上 CN1 从 GND 起编号。USB 供电时避免并入第二路 5V。喇叭接 CN2 的两个输出端，桥接输出的负端不能接地。

| CN1 | 信号 | S3-Zero |
|---|---|---|
| 1、2 | GND、5V | GND、5V |
| 3 | AMP_EN | GPIO10 |
| 4、5 | SDA、SCL | GPIO8、9 |
| 6 | MCLK | GPIO4 |
| 7、8、9 | MIC_BCLK、MIC_LRCK、MIC_DATA | GPIO5、6、7 |
| 10、11、12 | PLAY_DATA、PLAY_BCLK、PLAY_LRCK | GPIO11、12、13 |

- I2S0 接 ES7210，TDM 四槽依次映射到物理 MIC1–4 的槽号为 0、2、1、3。PGA 固定 30 dB。
- I2S1 驱动 ES8311，左右两个 I²S 槽写入同一单声道样本。两颗芯片共用 GPIO4 的 4.096 MHz MCLK，分别使用 256 倍和 128 倍采样率。
- 播放任务按 2 ms 处理，TinyUSB 依据 FIFO 水位反馈主机。功放上电默认关闭，有非零样本才开启，流关闭或静音时关闭，连续静音约 200 ms 后关闭。DAC 由驱动设置为 −15 dB。
- 启动时检查 ADC 与 DAC 配置，两颗芯片都需接好。系统以 USB Audio 2.0 枚举，无 CDC 串口。

## 构建与复测

在 ESP-IDF 6.0.1 环境从仓库根目录进入本目录，使用独立构建。依赖 esp_codec_dev 1.6.2、TinyUSB 0.19.0~3。

~~~powershell
Set-Location firmware/s3-zero-uac
idf.py build
~~~

1.10 使用单 factory 分区。已有相同引导程序及分区布局时，可单独更新应用。先备份并核对目标序列号、分区表、镜像。按住 B 接入 USB 后松开，核对新串口。以下示例将 COMxx 替换为实际端口。

~~~powershell
python -m esptool --chip esp32s3 --port COMxx --before no-reset --after no-reset write-flash 0x10000 build/xingtun_k01_uac.bin
python -m esptool --chip esp32s3 --port COMxx --before no-reset --after watchdog-reset verify-flash 0x10000 build/xingtun_k01_uac.bin
~~~

Windows 主机安装 numpy 和 sounddevice。先停止占用声卡的程序。无参数只列设备，--play 将播放两声低电平短音并在内存中检测四路信号，不存储或上传录音，不切换系统默认设备。

~~~powershell
python check_duplex.py
python check_duplex.py --play
~~~

[1.10 实测记录](VALIDATION.md) · [下一版 USB 在线升级规划](USB_UPDATE_PLAN.md)
