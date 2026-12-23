# K01 本地调音 · 1.12-tune

此页记录 1.12-tune 的临时调音。1.20-usb 及后续版本增加断电保存和升级，使用 [新版说明](USB_UPGRADE.md)。新版面板的「临时应用」对应下文的「应用到声卡」。

适用于 S3-Zero + K01 杜邦线样机。连接 USB 后可独立于 Voice Lab 调音。无需开启录音、播放或登录平台。此版只在 RAM 中保存设置，重启会清除设置。关闭面板不会复位参数。请勿依赖此静音功能在重启后继续保护隐私。

## 操作

在 Windows Python 3.12 环境运行下列命令。面板需要 Tk。首次连接多台设备时给面板加 --serial 和目标 USB 序列号。

~~~powershell
python -m pip install hidapi==0.16.0
python k01_panel.py
~~~

1. 核对板子序列号。拖动滑块、勾选静音后点击「应用到声卡」。写入后会读回确认。
2. 四麦数字增益为 −24 到 +12 dB，四路同步。原模拟前置增益保持 30 dB。增益过大可能削波，建议每次增加 3 dB 试听。
3. 扬声器衰减为 −60 到 0 dB。0 dB 保持原音量。Windows 音量和静音仍独立生效。设备端任一静音不会被 Windows 取消。
4. 需要复位时点击「填入默认值」，再点「应用到声卡」。若另一程序已修改参数，先点「重新读取」。

## 命令行

~~~powershell
python k01_status.py
python k01_tune.py
python k01_tune.py --serial <序列号> --mic-db 3 --speaker-db -6
python k01_tune.py --serial <序列号> --speaker-mute
python k01_tune.py --serial <序列号> --mic-db 0 --speaker-db 0 --no-mic-mute --no-speaker-mute
~~~

把 <序列号> 换成查询到的 12 位序列号。未传的参数保持原值。HID 接口 4 保留只读状态报告 1，增加调音报告 2。报告 2 总长 64 字节，包含报告 ID、K01T、协议版本 1、静音位图（位 0 四麦，位 1 扬声器）、两个有符号 8 位 dB 值、32 位小端参数版本、12 字节序列号和 39 个零字节。写操作必须携带当前版本，接受后加一。只支持调音，不能传输固件。

## 开发与验证

在源码目录使用 ESP-IDF 6.0.1。verify_preview 需要先按 PREVIEW.md 构建其他三个目录。test_tuning.c 可用本机 C11 编译器编译和运行，用于验证解析、参数边界和饱和运算。

~~~powershell
idf.py -B build-tune -DK01_PREVIEW=tune build
python -m unittest -v test_k01_status test_k01_tune verify_preview
~~~

实机复测依赖 hidapi、numpy 和 sounddevice。确认环境允许发声和本地采集，先恢复默认值，保持单台 K01 空闲。运行 python check_tuning.py --serial <序列号> --play 后会播放低电平短音并在内存分析四麦数据。测试结束会尝试恢复默认值，中断后可用面板重新读取。详见 [实测记录](VALIDATION.md)。
