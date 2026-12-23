# S3-Zero + K01 通过 USB 在线升级和保存调音

1.25-usb 支持[四档场景、独立微调与 EQ](SCENES_125.md)，扩展报告 2 和 3，请先更换配套工具。

1.24-usb 使用[单控制接口双向声卡](DUPLEX_124.md)。HID 接口从 4 移到 3。升级前先更换到新版工具，兼容升级前后的接口号。用旧版工具升级可能在重连时找不到已升级的板，先用新版查询，切勿盲目重刷。

1.23-usb 新增 [会议模式](MEETING.md)，可与增益一起保存。请使用本目录新版面板。下文 1.20 至 1.22 是先前升级验证记录。

仅用于 4 MiB S3-Zero、K01 V1.0 和本项目接线的实验样机。固件为 1.20-usb 及后续 USB 版。主机使用 Windows 本地工具，可从 HTTPS 下载，也可直接选择签名文件。设备不需要 Wi-Fi。不包含 Voice Lab 云端发布、网页任务或远程运维权限。

## 操作员

1. 打开 K01 调音面板，核对序列号。选择「临时应用」可试听，不改开机设置。「应用并断电保存」写入四路共用的数字增益、扬声器衰减和两路静音。开机先读取 NVS，再启动 USB。Windows 系统音量和模拟 PGA 独立于这里的设置。
2. 保存和升级前停止采集、播放和 Voice Lab 实验。升级时不要操作其他调音工具。先保存需要保留的临时参数。设备忙时关闭占用程序，再点「重新读取」。如保存失败，切勿假定静音已经持久化。
3. 点击「USB 升级」，选择 .k01 文件或粘贴 HTTPS 链接，点击「检查升级包」。核对目标版本和设备序列号后确认。传输中保持 USB 连接。等待设备重启、重新枚举和本机自检。结束时工具会检查同一序列号、目标版本、备用槽、应用 ELF 摘要和已保存的参数。
4. 若传输断开，先检查设备实际版本。未完成的传输在空闲 15 秒后终止。重新连接后从头传输，不依赖断点续传。若已切换启动槽，不要重复刷同版，先确认设备有没有完成自检。未通过自检的试运行映像请求回滚。
5. 要还原开机默认值，点击「填入默认值」再点「应用并断电保存」。1.25 默认按钮保留静音，已保存的参数还包括会议开关、场景、四路微调及 EQ。重复保存同一组值不会再次写入 NVS。

## Windows 命令行

Python 3.12 环境安装 hidapi、cryptography。图形界面另需 Tk。下列命令在本目录执行。把 SERIAL 替换为十二位序列号。升级工具不加 --apply 时只预检。示例中的 1.21 只适用于 1.20 设备。

~~~powershell
python -m pip install hidapi==0.16.0 cryptography==46.0.7
python k01_status.py
python k01_panel.py --serial SERIAL
python k01_tune.py --serial SERIAL --mic-db 3 --speaker-db -6 --save
python k01_update.py K01-121.k01 --serial SERIAL
python k01_update.py K01-121.k01 --serial SERIAL --apply
~~~

## 开发、签名和首次迁移

- 在 ESP-IDF 6.0.1 环境使用独立构建目录。版本号 120、121、122 分别表示 1.20、1.21、1.22。每次正式签发必须递增。只允许应用镜像，不能把 bootloader、分区表、整片 Flash 或裸应用传给升级器。
- Windows 签名工具另需 pywin32。开发私钥使用当前账户的 DPAPI 保护，存放在 %LOCALAPPDATA%/XingTunAI/K01Signing/usb-lab-v1.dpapi。固件和客户端只包含 main/k01_public.h 中的公钥。保留原 Windows 签名身份，丢失私钥会影响后续发版。--init 只用于全新实验身份，已有任一密钥文件就拒绝覆盖。不要将开发密钥用于量产，不在源码或发布包中放置私钥、设备备份或用户凭证。
- 版本 1.12-tune 或更早的单分区设备没有 USB 写入能力。首次迁移前核对 MAC、硬件、启动安全状态、4 MiB 容量、原始分区和未分配区，完整回读并验证可恢复备份。只有确认目标板与授权后才在 ROM 下载模式写入配套引导程序、分区表、初始 otadata 和 ota_0。不得整片擦除、写入填充镜像或修改 eFuse。逐段校验并在重启前复核原 0x9000–0xffff 数据。首次装机前没有上一版 OTA 槽可回滚。必要时按住 B 接入 USB，按设备序列号和备份摘要核对后用原始备份救援，恢复会覆盖备份后的设置。
- 常规升级只写非活动应用及 OTA 启动元数据。开发签名保护此 USB 更新通道，不能代替芯片安全启动或硬件防降级。持有物理下载权限的人仍可使用 ROM 下载模式。

~~~powershell
idf.py -B build-usb -DK01_PREVIEW=usb -DK01_RELEASE=121 build
python k01_sign.py build-usb/xingtun_k01_uac.bin K01-121.k01
python -m unittest -v test_k01_status test_k01_tune test_k01_update
~~~

## 协议与恢复

保留 1.12 的报告 1 和 2。报告 1 的载荷偏移 53 增加能力位，位 0 为升级，位 1 为保存。报告 3 总长 64 字节，含 1 字节报告 ID。SET 依次为操作码、32 位会话、32 位偏移、1 字节有效长度和 53 字节数据。GET 包含 K01U、协议 1、阶段、错误、存储状态、会话、已接收偏移、运行版本、32 字节 ELF 摘要、已保存参数字和保留位。多字节整数为小端。每次仅接收一个在途请求，分块重复时返回已有偏移。

K01OTA1 包的前 64 字节为固定头，包含板型、布局 2、版本、应用长度和 SHA-256。随后为 64 字节 P-256 ECDSA 签名和原始应用。固件在第一次擦除前验签，接收完成后由 ESP-IDF 校验映像，再从备用分区读回全量 SHA-256。只有项目、版本和摘要均符合才切换启动目标。试运行时检查音频芯片初始化、I²S 收发和 USB HID 就绪，约 30 秒超时。此检查不代表通过声学测试。

调音写入独立命名空间 k01audio 的 tune_v1 单个 u32，包含格式版本、静音位和两个增益。保存时校验序列号、参数版本，提交后回读。初始化失败不擦除 NVS。参考 [ESP-IDF OTA](https://docs.espressif.com/projects/esp-idf/en/stable/esp32s3/api-reference/system/ota.html) 和 [NVS 存储](https://docs.espressif.com/projects/esp-idf/en/stable/esp32s3/api-reference/storage/nvs_flash.html)。
