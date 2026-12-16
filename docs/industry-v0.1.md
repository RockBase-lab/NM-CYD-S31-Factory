# NM-CYD-S31 工控板 v0.1 产测

引脚以 `SCH_NM-S31-industry-v0.1.pdf` 第 1 页底部图框内的实接电路为准，工控板 CN2 与底板 CN2 同脚号对接。GPIO 由底板原理图和板对板连接器的网络对应关系确定。断电安装工控板，拆下 LCD-280-Module 顶板和 DVP 摄像头，避免占用 RGMII、SPI 和现场总线引脚。

## 引脚连接

| 设备 | 工控板 CN2 | ESP32-S31 或底板连接 | 工控板侧 |
| --- | --- | --- | --- |
| YT8531DC 管理 | 34, 35, 36, 37 | GPIO7 RESET_N、GPIO6 MDIO、GPIO5 MDC、GPIO4 INT_N | U5。复位低有效，固件通过 MDIO 查询状态 |
| YT8531DC RGMII TX | 21–26 | GPIO8–13，依次为 TXD0、TXD1、TXD2、TXD3、TX_CTL、TX_CLK | U5 → T1 磁性组件 → RJ45 |
| YT8531DC RGMII RX | 14–19 | GPIO14–19，依次为 RX_CLK、RX_CTL、RXD3、RXD2、RXD1、RXD0 | U5，PHY 地址由驱动扫描 |
| ST7789 SPI | 43–47 | GPIO57 SDO、GPIO56 MOSI、GPIO55 CS、GPIO54 DC、GPIO53 SCK | FPC2.12–16，按相同信号顺序 |
| ST7789 复位与背光 | 49, 50 | GPIO47 LCD_RST、GPIO46 LCD_BL | FPC2.17 复位低有效，Q2 背光高有效 |
| FT6336 I²C 电容触摸 | 41, 40, 4, 5 | GPIO0 SDA、GPIO1 SCL、GPIO38 INT、TCA9554 EXIO0 RESET | 分别接 FPC3.2–5。FPC3.1 为 3.3 V，FPC3.6 为 GND |
| USB 2.0 Host | 11, 12 | 原生 USB D−、D+ | USB2 Type-A。U7 的 EN 由 R53 上拉至 5 V |
| Classical CAN | 51, 52 | GPIO45 TX、GPIO44 RX | U8 SIT1050T；U4.3 CAN_H、U4.2 CAN_L |
| 两线半双工 RS485 | 54, 53 | GPIO40 TX、GPIO42 RX | U9 SIT3088EESA；U4.5 A、U4.4 B |
| CAN / RS485 公共地 | — | GND | U4.1 |
| 继电器 K1 | 38 | GPIO3，底板网络 `LCD_R3`，低有效 | `RELAY_CTL` 经 U10 光耦和 Q1 驱动 5 V 线圈。U11.1 COM、U11.2 NO、U11.3 NC |

上电前检查实物的两条接收路径。CAN 图注称 5 V RX 链路应 DNP，器件旁实际标号为 **R59**，图注写作 **R39**。以 **U8 RXD → GPIO44** 的网络核对，装上安全的逻辑电平转换后才能做双向测试。RS485 图中 **U9 RO → R57 → GPIO42** 直连，U9 使用 5 V，需核实 RO 高电平并在需要时加电平转换。RS485 的 Q3 用 TX 电平控制 DE/RE，固件无需分配 RTS。图中 R60、R62 各提供 120 Ω 终端，具体接法以实物为准。两块工控板点对点做 CAN 产测时，两端的 CAN 120 Ω 终端拨码均置 ON；断电后在 CAN_H 与 CAN_L 之间应测到约 60 Ω。CAN 和 RS485 分别接入同一工位的已知正常对端及信号地。

底板与工控板 USB-A 共用原生 USB 数据线。工位通过 **CH340C 的 UART0** 操作，USB 外设只插工控板 USB-A。接入外设前可在工控板 USB-A 测量 5 V VBUS。

### FT6336 与继电器

FT6336 的 7 位 I²C 地址为 `0x38`，与底板可选的 AHT20（U10）相同。测试前将同一总线上的 AHT20 隔离。程序在 `0x20` 或 `0x21` 查找 TCA9554，用 EXIO0 拉低触摸复位 20 ms，释放后等待 200 ms，再读取 FT6336 芯片 ID。

固件以开漏方式控制 GPIO3，启动时保持继电器释放。产测时将 U11 与外部负载断开，用万用表通断档接 U11.1（COM）与 U11.2（NO）。

## 编译与烧录

```powershell
pio run -e nm-cyd-s31-industry-factory
pio run -e nm-cyd-s31-industry-factory -t upload --upload-port COM3
pio device monitor -e nm-cyd-s31-industry-factory --port COM3
```

开机后查看红、绿、蓝、白、黑五色色条。显示正常时，在 10 秒内点击并松开 **OK**。固件同时检查 FT6336 坐标和 GPIO38 中断。超时会将 LCD 与触摸都记为失败并停止测试。若只是漏点，可在失败页点 **Retest**。若触屏无法响应，可通过 UART0 输入 `run lcd` 重新初始化并开始确认。

通过开机检查后，在屏上选择项目并点 **Start**。点 **Run all** 可逐项检查剩余外设，点 **New** 可清空结果并开始换板检查。CAN 和 RS485 开测前需确认两条 RX 均符合 3.3 V 输入要求。七项通过后，`list` 显示 `BOARD PASS`。串口仍接受 `list`、`run <名称>`、`run all`、`new` 和 `fieldbus ready`，使用实际 UART0 端口，设置为 115200、8N1。

| 命令 | 测试及通过条件 |
| --- | --- |
| `run eth` | 板卡从 DHCP 获取 IPv4 地址后自动发现同网段 PC。要求 1000 Mb/s 全双工，TCP 双向各传送并校验 2 MiB，并执行双向 UDP 测速。屏幕和串口报告 TCP、UDP 的 TX/RX 吞吐。 |
| `run lcd` / `run touch` | 重跑 240×320 ST7789 和 FT6336 联合检查。FT6336 芯片 ID 寄存器 `0xA3` 应返回 `0x64`，有效单指点按必须产生 GPIO38 下降沿。 |
| `run usb` | 将一只已格式化为 FAT32 的 USB 2.0 High-Speed U 盘直接插入工控板 USB-A。15 秒内检测到 MSC 设备后，挂载现有卷、写入并同步 1 MiB 临时文件、关闭后重新打开逐字节校验，再删除临时文件并卸载。屏幕和串口均显示 VID/PID、协商速度、读写量、平均读写速度和结果。 |
| `run can` | 使用工控工装运行双向测试。Classical CAN 500 kbit/s，标准帧 `0x533` 请求、`0x534` 应答。 |
| `run rs485` | 使用工控工装运行双向测试。9600、8N1，两线半双工，应用帧带 CRC-16。 |
| `run relay` | 观察 COM–NO 先断开，再闭合 5 秒，最后断开。点 **Pass** 或 **Fail**，也可从 UART0 输入 `p` 或 `f`。超时记为失败。等待判定时线圈已释放。 |

### 常驻 CAN / RS485 工装

将工装环境 `nm-cyd-s31-industry-fixture` 烧录到已校正的工控板，将 `nm-cyd-s31-industry-factory` 烧录到被测板。工装上电后使用直连 SPI 的 ST7789 显示 CAN 和 RS485 状态，无需触摸确认。两条总线分别显示 `WAIT START`、`START ACK` 或 `START TX ERR`、`RUNNING`、`DONE` 或 `TIMEOUT`，以及会话号、已校验帧数、位错误和发送失败数。CAN 区还显示 TEC、REC、ACK 错误数。`DONE` 表示工装已处理报告请求，产测判定看被测板。工装 UART0（115200、8N1）输出 `READY`、会话号和测试统计。

```powershell
pio run -e nm-cyd-s31-industry-fixture
pio run -e nm-cyd-s31-industry-fixture -t upload --upload-port COM7
pio run -e nm-cyd-s31-industry-factory -t upload --upload-port COM3
```

断电时将两板 U4 的 CAN_H、CAN_L、RS485 A、B 和信号地逐一同名相接，核对两端 RX 电平和终端电阻。上电后确认被测板屏幕和触摸，确认两条 RX 电平后从屏幕选择 CAN 或 RS485，或从被测板 UART0 输入 `fieldbus ready` 后运行 `run can`、`run rs485`。两项也包含在 `run all` 中。工装界面保持 `WAIT START` 时，查看 CAN RX 计数并核对被测板串口的 `CAN ACK`、`ACK_errors`、`TEC` 和 `REC`；工装显示 `START TX ERR` 表示已收到 START，但应答发送失败。

RS485 测试中被测板是主机，工装是从机；主机主动发 START，从机只对收到的有效请求应答。两板直连时，RS485 终端独立使用 SW8 第 2 位（CAN 是第 1 位），在两个总线端点分别启用。端子按 U4.5 A、U4.4 B、U4.1 GND 对接。工装屏幕的 `RX ... TXrx ...` 显示累计收到的原始字节及发送完成时已进入 UART 接收缓冲的字节。握手失败时对照两端串口的 `bytes`、`during_tx`、`valid`、`opposite`（通过 CRC 的反方向帧，可能是本机回读）和 `CRC/incomplete`。工装 RX 字节数始终为零时，先检查主机 GPIO40、U9 的 DI/DE 和 A/B 是否有波形，再检查工装 U9 的 RO 到 GPIO42。工装显示 `START ACK` 时，从机 UART 已写出应答，结合主机 RX 字节和错误计数检查回程。

每条总线独立发送 START 并建立会话，随后交换 256 组带序号的已知 32 位数据，最后读取工装统计。每组数据发送一次。屏幕显示往返成功率、超时、载荷错误和两端线路统计，串口同时显示两方向的载荷错误位数及实际比较位数。初始合格条件为 256/256 组双向匹配、收齐工装统计且发送失败、载荷错误和线路错误均为零。CAN 线路错误计数包含 TWAI 报错和本机接收队列溢出。RS485 计数包含已识别帧的 CRC 错误和不完整帧。被控制器或 CRC 丢弃的内容无法逐位比较，通常表现为超时，所以显示的载荷误码率只针对实际比较的位。

使用原来的 PC 适配器时，在被测板串口执行 `run can echo` 或 `run rs485 echo`。PC 端仍用 `python scripts/industry_peer.py can can0`（Linux SocketCAN，500 kbit/s）或 `python scripts/industry_peer.py rs485 COM7`（自动方向控制的 USB–RS485，需安装 pyserial）。单次回显供排障使用。

### 常驻以太网工装

串口按 PHY、链路协商、DHCP、工装发现的顺序输出诊断。链路等待和 DHCP 各有独立的 20 秒时限。等待链路时打印 MDIO 的 BMCR/BMSR、载波和自协商状态。拿到地址后打印 IPv4、掩码、网关及 UDP 广播目标。测试之间保持以太网接口运行，重插网线时串口仍显示链路和 IPv4 事件。

在和板卡连接到同一 VLAN 的 PC 上运行一次 `python scripts/industry_peer.py eth-server`。服务持续等待后续板卡，不需要输入板卡 IP。PC 防火墙需允许工位网络的 TCP 和 UDP 8080 入站。同一网段运行一个工装服务，测试时在板卡屏上选择 `eth`，或从串口输入 `run eth`。使用 Ctrl+C 停止服务。

UDP 测速需要更新板卡固件和工装脚本，并额外放行工装 PC 的 **UDP 8081**。TCP 8080 负责交换 UDP 测试参数和收发统计。UDP 两个方向分开执行，使用 1400 B 数据报和序号，10/100/1000 Mb/s 链路的目标发送速率分别为 9/90/300 Mb/s，每方向计划发送约 1 秒。吞吐按唯一实收数据报计算。串口和工装日志分别列出丢包 `loss`、未成功交给发送套接字的 `local_drop`、乱序 `reordered` 和重复 `duplicate`。屏幕上的 UDP 丢包数包含本地发送未提交的包。UDP 功能检查要求两方向均有有效数据且控制往返完成。当前吞吐和丢包用于记录，未设置性能门槛。若 TCP 数据校验失败，固件仍尝试 UDP 测试，便于对照传输故障。

百兆下载对照时，在同一台有线工装 PC 上用 `python -u scripts/industry_peer.py eth-server --download-batch-kib 16` 启动，连续执行三次 `run eth 100`。停止工装服务后，分别以 `--download-batch-kib 32` 和 `--download-batch-kib 64` 重启，每档执行三次。默认使用 16 KiB，也可指定 2 KiB。工装启动和连接日志均标明 `download_batch`。各档下载总量、数据内容和校验协议一致，现有固件可直接测试。对照板端 RX 吞吐中位数及 `[eth] RX` 的 `wait=` 统计。

排查间歇失败时，保留与板卡串口同一轮的工装 `ACCEPT` 和 `FAIL` 日志。工装的 `stage` 标明超时或断连发生在哪一步，`stage_io` 是该步的进度，`rx` 是 Python 已实际读取的上传有效负载，`tx_queued` 是已交给 PC 套接字的下载有效负载。两项均以字节计，板端 `queued` 与 PC 的 `rx` 含义不同。`last_rx` 为最后一次收到任何 TCP 协议数据的时间，`idle_ms` 为距该次接收的时间。若发现上传数据不匹配，`offset` 标出首个错字节的位置，从 0 开始计数。

- `stage=upload-recv rx=0/2097152 B` 表示工装应用尚未读到任何上传有效负载。结合抓包查看板卡是否发出数据、交换机端口是否新增 CRC/FCS 错误。
- `stage=upload-recv` 且 `rx` 停在中间值时，在工装端对照 TCP 数据、ACK 和通告窗口。必要时再从交换机镜像板卡端口，确认 ACK 是否到达板卡。
- `stage=verify-recv` 表示工装已排队发送全部下载数据，仍在等板卡校验应答 `V`。应结合板卡日志确认它收到并校验了多少数据。

1000 Mb/s 是 PHY 协商速率。TX/RX 是 2 MiB 有效负载的应用层平均吞吐，目前不设吞吐合格下限。板卡和 PC 各自计时，读数可以略有差异。CAN、RS485 脚本也会持续等待后续请求。工控板实机、端口吞吐和电气指标待工位验证。

可在串口依次执行 `run eth 10`、`run eth 100`、`run eth 1000` 做分速率诊断。交换机端口保持自动协商，并确认支持 10/100/1000 Mb/s 全双工。固件通过 PHY 广告寄存器只公布指定档位的全双工能力，切换档位会重启网口并重新协商。只有实际协商速率与目标一致时才开始双向各 2 MiB 的校验，工装脚本可直接沿用。诊断结果单独写到串口。普通 `run eth` 或屏幕上的以太网产测会恢复原始 PHY 广告，并继续按千兆全双工判定。

USB 产测使用 EspUsbHost 2.11.1。写入时间包括文件同步和关闭，读取时间包括内容校验，两者均按 KiB/s 报告。首次测试请选用已知正常且有至少 1 MiB 空闲空间的 U 盘。固件不格式化盘，也不覆盖同名文件。请等结果出现后再拔盘。若中途拔盘或清理失败，可能留下串口中报告的 `NMxxxxxx.TMP`。无线网卡联网需另行验证。
工控主板的 240×320 ST7789 经 FPC2 使用独立 SPI。UART0 输入 `lcd bars` 可保持全屏五色色条，输入 `run lcd` 恢复 LCD 与 FT6336 的联合检查。两种模式都先以 SPI Mode 0、10 MHz 写入五色色条，再打开显示。若全屏色条也不可见，在 FPC2 测量 3.3 V、LCD_RST、CS、DC、SCK 和 MOSI。黑屏时仍可用 `run usb` 单独执行 U 盘读写诊断，结果输出至串口。
