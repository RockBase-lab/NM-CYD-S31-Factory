# NM-CYD-S31 生产测试

[English](README.md) · [实机验收待办](TODO.md)

本项目使用 PlatformIO 为 NM-CYD-S31 底板和 LCD-280-Module 顶板提供独立工位固件。LCD 工装不可用时，可继续通过串口测试底板。实测结果和剩余验收项见 [TODO.md](TODO.md)。

## 固件变体

| PlatformIO 环境 | 待测件 | 操作方式与工装 |
| --- | --- | --- |
| `nm-cyd-s31-base-factory`（默认） | NM-CYD-S31 底板 | 通过 CH340C 串口操作，可拆下 LCD。 |
| `nm-cyd-s31-base-factory-lcd` | NM-CYD-S31 底板 | 使用已知正常的 LCD-280-Module 作为触屏工装。 |
| `lcd280-module-factory` | LCD-280-Module 顶板 | 使用已知正常的 NM-CYD-S31 底板作为驱动工装。 |
| `nm-cyd-s31-industry-factory` | NM-CYD-S31 工控板 v0.1 | 通过 UART0 操作，覆盖千兆以太网、ST7789、FT6336 I²C 电容触摸、USB Host、CAN、RS485 和 GPIO3 继电器。[工控板接线与测试](docs/industry-v0.1.md) |

底板环境用 `NM_FACTORY_USE_LCD` 选择交互方式，`0` 为串口，`1` 为触屏。串口版跳过 LCD 和 CST820 初始化，背光默认关闭，电池采样期间临时拉高 EXIO4。

## 编译与烧录

在项目根目录通过 PlatformIO Core 执行以下命令。项目固定使用 pioarduino ESP32 平台 `61.04.00`。

```powershell
pio run -e nm-cyd-s31-base-factory -e nm-cyd-s31-base-factory-lcd -e lcd280-module-factory
pio run -e nm-cyd-s31-base-factory -t upload --upload-port COM3
pio device monitor -e nm-cyd-s31-base-factory --port COM3
```

按工位替换环境名和 CH340C 的实际串口号。烧录前关闭占用该串口的终端会话。UART0 使用 `115200` 波特率、8N1、无流控，接受 CR、LF 或 CRLF。PuTTY 选择 **Serial**，把 **Local echo** 和 **Local line editing** 都设为 **Force off**。固件会逐键回显并处理退格。

构建产物位于 `.pio/build/<环境名>/`。空白板可使用 PlatformIO 的 upload 目标，也可从 `0x0` 烧录合并镜像 `firmware.factory.bin`。该镜像中的 ESP32-S31 bootloader 位于 `0x2000`。已使用本项目 bootloader 和分区表的板子，可从 `0x10000` 单独更新应用镜像 `firmware.bin`。

## 底板工位

1. 断电接好 CN3 喇叭，触屏模式使用新版 LCD-280-Module。测试 DVP 时，断电拆下 LCD-280-Module、FPC2 上的 HAT 和 P1 GPS 外设，装好摄像头并使用串口固件。
2. 插入使用 MBR 分区表的 FAT32 microSD 卡，将配套测试文件复制到卡根目录。内容校验兼容 LF、CRLF 和 UTF-8 BOM。[NM_S31.TXT](fixture/NM_S31.TXT)
3. 在串口输入 `run all`，或按编号执行单项测试。使用触屏工装时可选择项目后点 **Start**，也可在总览点 **Run next**。

| 串口命令 | 用法 |
| --- | --- |
| `help`、`list` | 查看可用命令或当前各项结果。 |
| `run 1` 至 `run 8`、`run all` | 执行单项测试，或清空结果并开始整轮。 |
| `next`、`retry` | 执行首个待测或跳过项，或在确认和结果界面重跑当前项。 |
| `pass`、`fail`、`skip` | 在确认提示后提交判定。按键测试进行时也可用 `skip`。 |
| `cancel`、`new` | 取消当前测试或整轮，或清空结果开始测试新板。 |

| 编号 | 项目 | 通过条件 |
| --- | --- | --- |
| 1 | WS2812 | 确认低亮度红、绿、蓝、白、灭的顺序。 |
| 2 | 电池电压 | EXIO4 打开分压后采集 8 次 GPIO43，再恢复原输出电平。固件输出 ADC 采样范围，按名义 2 倍换算检查电池估算值是否在 3300–4250 mV。 |
| 3 | microSD | 在 SDMMC slot 0 以 20 MHz、4-bit 挂载 FAT 并核对配套文件。挂载失败时通过只读 1-bit 回退和扇区读取辅助诊断。 |
| 4 | DVP 摄像头 | 串口版取得 3 帧有效数据并输出帧校验值。新版 LCD-280-Module 与 DVP 共用引脚，触屏版将本项记为 `SKIP`。 |
| 5 | 按键 | 30 秒内依次按下并松开 EXIO P6、EXIO P7 和 BOOT（GPIO61）。起测前已按住的按键需要先释放。 |
| 6 | 喇叭与麦克风 | 通过 ES8311 播放 600 Hz 和 1200 Hz 两段音，同时采集板载麦克风。操作员确认原声和从内存回放的 1.05 秒录音里都能听到两段音。 |
| 7 | 蜂鸣器 | 确认 EXIO P5 驱动蜂鸣器发出两声短响。 |
| 8 | AHT20 | 软复位后读 3 帧，每帧读取后等 300 ms 再触发下一帧。要求 CRC 正确，温度在 −10–60 °C，湿度原始值严格介于零和满量程之间。 |

八项全通过时显示 `BOARD PASS`。任一项记录失败时 WS2812 亮低亮度红灯，八项全通过时亮低亮度绿灯。`run all` 遇到人工确认项会停下来等待判定。

## LCD-280-Module 顶板工位

断电后将待测顶板装在已知正常、已烧录 `lcd280-module-factory` 的 NM-CYD-S31 工装底板上。开机后 30 秒内点击四个触摸目标。检查红、绿、蓝、白、黑五条色带，然后点 **PASS** 或 **FAIL**。两项通过后显示 `TOPBOARD PASS`。失败后可点 **Retry**，通过后可点 **Next module**。更换顶板前请断电。

ST7701S 通过 GPIO47 复位，通过 GPIO55（CS）、GPIO53（SCL）、GPIO56（SDA）进行 9 位三线 SPI 初始化。像素继续使用 480 × 640 RGB565 和 20 MHz 像素时钟。初始化后由 EXIO4 打开背光。触摸使用 CST820 原始坐标。[实机验收待办](TODO.md)

## 板级接线与变体扩展

- 当前底板版本的 `EXIO_INT` 接 GPIO39，GPIO60 空置。地址为 `0x20` 的 TCA9554 通过 EXIO4 控制背光和电池分压。按键测试用 GPIO39 下降沿和 GPIO61 电平变化通知主循环读取，消抖为 30 ms，无事件时每 50 ms 补读一次。
- GPIO0 和 GPIO1 是共用 I²C 总线，GPIO0 也连接 WS2812。发送 LED 数据时，固件暂停 I²C 并将 SCL 拉低。[板级接口](src/board.h) · [总线切换](src/board.cpp)
- DVP 使用 EXIO2 控制高有效 PWDN，EXIO3 控制低有效 RESET。若当前 SDK 的默认 DVP 探测表缺少 OV5640，底板构建会注册 SDK 自带的 OV5640 驱动。[摄像头实现](src/camera.cpp)
- 新增顶板时，在 `src/topboards/` 实现显示和触摸接口，并添加 PlatformIO 环境，让共享顶板测试入口加载对应驱动。[顶板接口](src/topboard.h) · [顶板产测入口](src/topboard_test.cpp) · [PlatformIO 配置](platformio.ini)
