# 实机验收待办 / Validation Backlog

[English README](README.md) · [中文说明](README_zh.md)

以下记录来自既有串口日志和实机反馈。日志文件名指本地 `.cache/` 下的留档。串口单项通过、触屏变体编译成功、整机验收是三个独立的验证结果。

This backlog records earlier bench results and the checks still needed. Log filenames refer to local copies under `.cache/`.

## 底板 / Baseboard

- [ ] **AHT20 零湿度 / Zero humidity** · `run 8`。采用 `0xBA` 软复位和 300 ms 的帧间等待后，两轮共六帧 CRC 全部正确，温度为 26.38–26.41 °C，湿度原始值全部为 `0x00000`。先在相同环境下替换为已知正常的 U10，确保总线上只有一个 `0x38` 器件。若故障仍在，采样时测 U10 供电，并在器件焊盘检查 SDA/SCL。验收时三帧全部通过，且湿度随环境变化有响应。  
  Cross-check with a known-good U10, then inspect the supply and I²C waveforms at the sensor if the issue persists. Verify valid and responsive humidity readings. `aht20-after-reset.log`

- [ ] **电池 ADC 精度 / Battery ADC accuracy** · `run 2`。已移除 ESP32-S31 不支持的衰减设置。一次复测 GPIO43 为 1769–1771 mV，换算电池电压为 3541 mV，固件按现有范围判通过。用户另一次报告电池端约 3.8 V，固件约 3462 mV。让 EXIO4 保持高电平，在同一采样窗口测 BAT+ 和 GPIO43，并记录固件读数。先定位分压或 ADC 换算偏差，再确定产线误差限。需要注意，当前BAT_ADC_VCTL没有附新的值，依然使用EXIO4。  
  Measure BAT+ and GPIO43 in the same enabled sampling window. Compare both measurements with the firmware output before setting an accuracy limit. `serial-peripheral-diagnostics.log`

- [ ] **microSD 测试文件 / microSD fixture file** · `run 3`。旧 GPT 卡无法挂载。改用 MBR + FAT32 后，20 MHz、4-bit 已挂载并读出文件。卡上文件实读 22 字节，标准文件为 100 字节，首处不匹配在偏移 13。用标准文件覆盖卡根目录的同名文件，再跑到 `Fixture matched` 和 `PASS`。  **注意事项：当前microSD需要支持 MBR + FAT32 的SD卡。**
  Copy the supplied file to the root of the MBR/FAT32 card and confirm a full 4-bit content match. `serial-ov5640-and-sd.log` · `serial-sd-audio-final.log` · [NM_S31.TXT](fixture/NM_S31.TXT)

- [ ] **蜂鸣器声音 / Buzzer sound** · `run 7`。上次未完成听检，记为 `SKIP`。重跑并确认两声短响。若无声，检查 EXIO5 驱动及实物蜂鸣器是否与当前开关脉冲驱动匹配。  
  Confirm both beeps on the bench. If silent, check EXIO5 and the populated buzzer type. `run-all-peripherals.log`

- [ ] **WS2812 结果灯 / WS2812 result indicator**。旧版红、绿、蓝、白、灭自检已目视通过。用新版目视确认调暗后的自检白光、记录失败后亮红灯、八项全部通过后亮绿灯，并检查清空结果后熄灯。  
  Verify the dimmed self-test, red on a failure, green on eight passes, and off after clearing verdicts. `run-all-peripherals.log` · [状态灯实现 / Indicator logic](src/main.cpp)

## 顶板与触屏工装 / Topboard and Touchscreen Fixture

- [ ] **LCD-280 点屏与背光 / LCD-280 panel and backlight**。此前 EXIO4 已确认拉高，实机仍无背光和菜单。用正常顶板或修好的扩展板复测。若仍不亮，先核对 EXIO4 到背光驱动的使能、电源和 LEDA，再核对面板所需的初始化、RGB565 引脚和 20 MHz 时序。验收时顶板测试界面和五种色条均应可见。  
  Retest on a known-good or repaired module. Check backlight enable and power, then verify the panel initialization and RGB timing. Confirm a visible test screen and all five color bars. [LCD-280 驱动 / Driver](src/topboards/lcd280.cpp)

- [ ] **CST820 四角验证与校正 / CST820 four-target touch validation**。此前串口读到触摸芯片 ID `0xB7`。当前固件使用原始坐标。点屏恢复后采集四角坐标，核对方向和范围，再决定校正参数。验收时四个目标全部命中，且能通过触摸提交色条判定。  
  Record corner coordinates, verify orientation and bounds, and calibrate as needed. Confirm all four targets and the color-bar verdict controls. [触摸读取 / Touch readout](src/topboards/lcd280.cpp) · [顶板测试 / Topboard test](src/topboard_test.cpp)

- [ ] **OV5640 画面 / OV5640 image quality**。补充 OV5640 自动探测后，串口版已读到三帧 800 × 600 有效数据。新版 LCD 与 DVP 共用 GPIO47/53/55/56。使用与 DVP 引脚兼容的预览工装确认方向、颜色和运动表现。  
  Check orientation, color, and motion with a preview fixture that leaves the DVP pins available. `serial-ov5640-and-sd.log`

## 整轮验收 / Full Station Runs

- [ ] 底板单项问题解决后，使用同一版本固件执行 `run all`，保留八项判定与 `BOARD PASS` 汇总。顶板在独立工位保存四角触摸、色条和 `TOPBOARD PASS` 的结果。  
  Record a complete baseboard run and a separate topboard run with the firmware version and final verdict for each station.

## 已解决或通过的记录 / Resolved Issues and Verified Checks

| 项目 / Item | 记录 / Evidence |
| --- | --- |
| 串口命令 / Serial input | 已实现逐键回显与 CR、LF、CRLF 行结束处理，串口日志记录了实机命令执行。 Command input and verdicts were exercised on the device. `serial-sd-audio-final.log` |
| GPIO60 启动冲突 / GPIO60 boot strap | 当前硬件配置按新版走线使用 GPIO39 作为 EXIO_INT，GPIO60 空置。按该配置已多次通过 COM3 烧录，并进入应用。 Current wiring and the COM3 upload logs reflect the revised pin assignment. `upload-aht20-reset.log` |
| OV5640 探测 / OV5640 detection | SCCB 读到 ID `0x5640`。将 SDK 自带驱动加入自动探测表后，串口采集通过。 The detector registration restored frame capture. `serial-peripheral-diagnostics.log` · `serial-ov5640-and-sd.log` |
| 喇叭与麦克风 / Speaker and microphone | 两段原声和 1.05 秒录音的回放均由操作员听检确认，固件记录 `PASS`。 The operator heard both tones in the original playback and the microphone replay. `serial-sd-audio-final.log` |
