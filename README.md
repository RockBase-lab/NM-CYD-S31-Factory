# NM-CYD-S31 Factory Test

[简体中文](README_zh.md) · [Validation backlog](TODO.md)

This PlatformIO project tests the NM-CYD-S31 baseboard and the LCD-280-Module at separate stations. Use the serial baseboard firmware while the LCD fixture is unavailable. Bench results and remaining acceptance checks are tracked in [TODO.md](TODO.md).

## Firmware

| PlatformIO environment | Unit under test | Controls and fixture |
| --- | --- | --- |
| `nm-cyd-s31-base-factory` (default) | NM-CYD-S31 baseboard | CH340C serial console. An LCD is optional. |
| `nm-cyd-s31-base-factory-lcd` | NM-CYD-S31 baseboard | Known-good LCD-280-Module used as the touchscreen fixture. |
| `lcd280-module-factory` | LCD-280-Module topboard | Known-good NM-CYD-S31 baseboard used as the driver fixture. |
| `nm-cyd-s31-industry-factory` | NM-CYD-S31 Industry v0.1 | UART0 console for Gigabit Ethernet, ST7789 LCD, FT6336 I²C touch, USB Host, CAN, RS485, and the GPIO3 relay. [Wiring and factory test](docs/industry-v0.1.md) |

The two baseboard environments set `NM_FACTORY_USE_LCD` to `0` for serial or `1` for touch. The serial build skips LCD and CST820 initialization and leaves the backlight off except while EXIO4 is needed for battery sampling.

## Build and flash

Run these commands from the project root with PlatformIO Core. The project pins the pioarduino ESP32 platform to `61.04.00`.

```powershell
pio run -e nm-cyd-s31-base-factory -e nm-cyd-s31-base-factory-lcd -e lcd280-module-factory
pio run -e nm-cyd-s31-base-factory -t upload --upload-port COM3
pio device monitor -e nm-cyd-s31-base-factory --port COM3
```

Use the station's environment name and CH340C port. Close any terminal session using that port before uploading. UART0 uses `115200` baud, 8N1, and no flow control. The console accepts CR, LF, and CRLF. For PuTTY, select **Serial** and set **Local echo** and **Local line editing** to **Force off**. The firmware echoes keystrokes and handles backspace.

Build artifacts are under `.pio/build/<environment>/`. For a blank board, use the PlatformIO upload target or flash the merged `firmware.factory.bin` at `0x0`. The merged image contains the ESP32-S31 bootloader at `0x2000`. Use `firmware.bin` at `0x10000` for an application-only upload on a board that already uses the project's bootloader and partition table.

## Baseboard station

1. With power disconnected, fit the CN3 speaker and the revised LCD-280-Module for touchscreen operation. For the DVP test, disconnect the LCD-280-Module, FPC2 HAT, and P1 GPS accessory, then fit the camera and use the serial firmware.
2. Insert an MBR-partitioned FAT32 microSD card with the supplied fixture file in the card's root directory. The matcher accepts LF, CRLF, and a UTF-8 BOM. [NM_S31.TXT](fixture/NM_S31.TXT)
3. In the serial console, enter `run all` or run an individual test by number. With the LCD fixture, select a test and tap **Start**, or use **Run next** on the overview.

| Serial command | Action |
| --- | --- |
| `help`, `list` | Show commands or current verdicts. |
| `run 1` through `run 8`, `run all` | Run one item or clear verdicts and start a full run. |
| `next`, `retry` | Run the first pending or skipped item, or repeat the current item from confirmation or its result. |
| `pass`, `fail`, `skip` | Record an operator verdict when prompted. `skip` also works during the button test. |
| `cancel`, `new` | Stop the current test or full run, or clear verdicts for a new board. |

| No. | Check | Acceptance |
| --- | --- | --- |
| 1 | WS2812 | Confirm the low-brightness red, green, blue, white, and off sequence. |
| 2 | Battery voltage | EXIO4 enables the divider for eight GPIO43 samples and then returns to its previous output level. The firmware reports the ADC range and checks a battery estimate of 3300–4250 mV using the nominal 2× conversion. |
| 3 | microSD | Mount FAT at 20 MHz on SDMMC slot 0 in 4-bit mode and match the supplied file. The firmware uses a read-only 1-bit fallback and sector diagnostics to investigate mount failures. |
| 4 | DVP camera | Capture three valid frames and print their checksums in the serial variant. The revised LCD-280-Module shares DVP pins, so the touchscreen variant records this check as `SKIP`. |
| 5 | Buttons | Press and release EXIO P6, EXIO P7, and BOOT (GPIO61) individually within 30 seconds. Release any button held before starting. |
| 6 | Speaker and microphone | Play 600 Hz and 1200 Hz tones while recording the onboard microphone through the ES8311. Confirm both tones in the original sound and the 1.05-second recording replayed from memory. |
| 7 | Buzzer | Confirm two short beeps driven by EXIO P5. |
| 8 | AHT20 | Soft-reset the sensor and read three CRC-valid frames, waiting 300 ms after each reading before triggering the next one. Temperature must be within −10–60 °C and raw humidity must lie strictly between zero and full scale. |

The baseboard shows `BOARD PASS` once all eight checks pass. The WS2812 indicates a recorded failure in dim red and an all-pass result in dim green. `run all` pauses for operator verdicts where required.

## LCD-280-Module station

With power disconnected, install the topboard under test on a known-good NM-CYD-S31 running `lcd280-module-factory`. Tap the four touch targets within 30 seconds. Inspect the red, green, blue, white, and black bars, then tap **PASS** or **FAIL**. The firmware reports `TOPBOARD PASS` once both checks pass. Use **Retry** after a failure or **Next module** after a pass. Power down before changing modules.

The driver initializes the ST7701S using GPIO47 for reset and 9-bit, three-wire SPI on GPIO55 (CS), GPIO53 (SCL), and GPIO56 (SDA). Pixels use 480 × 640 RGB565 with the existing 20 MHz pixel clock. EXIO4 enables the backlight after initialization. The touch driver uses raw CST820 coordinates. [Validation backlog](TODO.md)

## Board wiring and extensions

- The current board revision routes `EXIO_INT` to GPIO39 and leaves GPIO60 unused. TCA9554 at `0x20` uses EXIO4 for the LCD backlight and battery divider enables. During the button test, GPIO39 falling edges and GPIO61 changes request an input read. The firmware uses 30 ms debounce and checks input levels every 50 ms if no event arrives.
- GPIO0 and GPIO1 carry the shared I²C bus. GPIO0 also drives the WS2812. During LED writes, the firmware pauses I²C and holds SCL low. [Board interface](src/board.h) · [Bus handoff](src/board.cpp)
- DVP uses EXIO2 for active-high PWDN and EXIO3 for active-low RESET. The baseboard build registers the SDK's OV5640 detector when the bundled SDK omits it from the default DVP probe table. [Camera implementation](src/camera.cpp)
- To add another topboard, implement the display and touch interface in `src/topboards/` and add a PlatformIO environment that builds the new driver with the shared topboard test entry point. [Topboard interface](src/topboard.h) · [Topboard test](src/topboard_test.cpp) · [PlatformIO configuration](platformio.ini)
