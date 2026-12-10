#include "../topboard.h"
#include "../board.h"

#include <display/Arduino_RGB_Display.h>
#include <Preferences.h>
#include <driver/gpio.h>
#include <esp_rom_gpio.h>
#include <soc/gpio_sig_map.h>
#include <soc/gpio_reg.h>
#include <soc/lcd_cam_struct.h>

namespace {
constexpr gpio_num_t lcdCs = GPIO_NUM_2;
constexpr gpio_num_t lcdClock = GPIO_NUM_53;
constexpr gpio_num_t lcdData = GPIO_NUM_56;
constexpr int touchIrq = 38;
constexpr uint8_t touchAddress = 0x15;
bool sharedResetReady = false;
constexpr int panelWidth = 480;
constexpr int panelHeight = 640;
// This CST820 module reports 240x320 coordinates although the panel is 480x640.
constexpr int touchRawWidth = 240;
constexpr int touchRawHeight = 320;
static_assert(panelWidth % touchRawWidth == 0 && panelHeight % touchRawHeight == 0,
              "Touch mapping must use exact integer scaling");
constexpr int touchScreenX[] = {26, 454, 26, 454};
constexpr int touchScreenY[] = {26, 26, 614, 614};
constexpr uint32_t touchCalibrationMagic = 0x43353832;  // "C582"
struct TouchCalibration {
    uint32_t magic;
    uint16_t x[4];
    uint16_t y[4];
};
TouchCalibration activeCalibration = {
    touchCalibrationMagic, {207, 8, 176, 61}, {265, 269, 54, 54}
};
bool hasSavedCalibration = false;

bool validCalibration(const TouchCalibration &candidate) {
    if (candidate.magic != touchCalibrationMagic) return false;
    for (unsigned index = 0; index < 4; ++index) {
        if (candidate.x[index] >= touchRawWidth || candidate.y[index] >= touchRawHeight) return false;
    }
    return abs(int(candidate.x[0]) - int(candidate.x[1])) >= 40 &&
           abs(int(candidate.x[2]) - int(candidate.x[3])) >= 40 &&
           abs(int(candidate.y[0]) - int(candidate.y[2])) >= 40 &&
           abs(int(candidate.y[1]) - int(candidate.y[3])) >= 40;
}

void loadTouchCalibration() {
    Preferences preferences;
    if (!preferences.begin("nm-cyd", true)) return;
    TouchCalibration stored;
    const size_t bytes = preferences.getBytes("touch280", &stored, sizeof(stored));
    preferences.end();
    if (bytes != sizeof(stored) || !validCalibration(stored)) return;
    activeCalibration = stored;
    hasSavedCalibration = true;
    Serial0.printf("[CST820] Saved calibration TL=%u,%u TR=%u,%u BL=%u,%u BR=%u,%u\r\n",
                   stored.x[0], stored.y[0], stored.x[1], stored.y[1],
                   stored.x[2], stored.y[2], stored.x[3], stored.y[3]);
}

bool saveTouchCalibration(const TouchCalibration &candidate) {
    Preferences preferences;
    if (!preferences.begin("nm-cyd", false)) return false;
    const size_t bytes = preferences.putBytes("touch280", &candidate, sizeof(candidate));
    preferences.end();
    return bytes == sizeof(candidate);
}
constexpr gpio_num_t rgbVsync = GPIO_NUM_45;
constexpr gpio_num_t rgbHsync = GPIO_NUM_44;
constexpr gpio_num_t rgbPclk = GPIO_NUM_40;
constexpr gpio_num_t rgbDe = GPIO_NUM_42;
constexpr int pixelClockHz = 20000000;
// The host changes data on falling edges; ST7701S samples it on rising edges (C3.DP=0).
constexpr bool pixelClockActiveNeg = true;
// 512*662 pixel clocks per frame gives approximately 59 Hz at 20 MHz.
constexpr uint8_t panelRtNi = 0x00;
constexpr int hsyncFrontPorch = 10;
constexpr int hsyncPulseWidth = 8;
constexpr int hsyncBackPorch = 14;
constexpr int vsyncFrontPorch = 2;
constexpr int vsyncPulseWidth = 4;
constexpr int vsyncBackPorch = 16;
constexpr int panelMinClocksPerLine = 512 + panelRtNi * 16;
static_assert(panelWidth + hsyncFrontPorch + hsyncPulseWidth + hsyncBackPorch >= panelMinClocksPerLine,
              "RGB horizontal total must satisfy ST7701S C2.RTNI");
constexpr size_t bounceBufferPixels = panelWidth * 16;
constexpr int dataPins[] = {15,16,17,18,19, 8,9,10,11,12,13, 3,4,5,6,7};
Arduino_ESP32RGBPanel rgb(rgbDe, rgbVsync, rgbHsync, rgbPclk,
                        3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 15, 16, 17, 18, 19,
                        1, hsyncFrontPorch, hsyncPulseWidth, hsyncBackPorch,
                        1, vsyncFrontPorch, vsyncPulseWidth, vsyncBackPorch,
                        pixelClockActiveNeg, pixelClockHz, false, 0, 0, bounceBufferPixels);
Arduino_RGB_Display lcd(panelWidth, panelHeight, &rgb, 0, false);

constexpr struct {
    gpio_num_t gpio;
    const char *name;
    unsigned fpcPin;
} scopeSignals[] = {
    {rgbVsync, "VSYNC", 14},
    {rgbHsync, "HSYNC", 15},
    {rgbPclk, "DOTCLK", 16},
    {rgbDe, "DE", 17},
};
int scopeSignal = -1;
uint32_t scopeStartedAt = 0;

struct PanelCommand {
    uint8_t command;
    uint8_t length;
    uint8_t data[16];
};

// GV028V0Q-N10-3QP0 vendor table, with COLMOD set for the FSD028B7079-A RGB565 wiring.
constexpr PanelCommand panelInit[] = {
    {0xff, 5, {0x77, 0x01, 0x00, 0x00, 0x13}},
    {0xef, 1, {0x08}},
    {0xff, 5, {0x77, 0x01, 0x00, 0x00, 0x10}},
    {0xc0, 2, {panelHeight / 8 - 1, 0x00}}, // BK0 LNESET: 640 lines, no line delta.
    {0xc1, 2, {0x11, 0x02}},
    {0xc2, 2, {0x07, panelRtNi}},
    // RGBCTRL: DE mode, low-active VS/HS, rising-edge sample, high-active DE.
    {0xc3, 1, {0x00}},
    {0xc7, 1, {0x06}},
    {0xcc, 1, {0x10}},
    {0xb0, 16, {0x80, 0xd0, 0xda, 0x0a, 0x0f, 0x06, 0x0b, 0x0b,
                0x09, 0x25, 0x08, 0x14, 0x11, 0x68, 0xac, 0x4f}},
    {0xb1, 16, {0x80, 0xdb, 0xe0, 0x0f, 0x11, 0x05, 0x08, 0x06,
                0x06, 0x21, 0x01, 0x8f, 0x0f, 0x25, 0xab, 0x4f}},
    {0xff, 5, {0x77, 0x01, 0x00, 0x00, 0x11}},
    {0xb0, 1, {0x2d}},
    {0xb1, 1, {0x61}},
    {0xb2, 1, {0x81}},
    {0xb3, 1, {0x80}},
    {0xb5, 1, {0x4e}},
    {0xb7, 1, {0x85}},
    {0xb8, 1, {0x21}},
    {0xb9, 2, {0x10, 0x1f}},
    {0xbb, 1, {0x03}},
    {0xbc, 1, {0x00}},
    {0xc1, 1, {0x78}},
    {0xc2, 1, {0x78}},
    {0xd0, 1, {0x88}},
    {0xe0, 3, {0x00, 0x00, 0x02}},
    {0xe1, 11, {0x04, 0xa0, 0x05, 0xa0, 0x04, 0xa0, 0x06, 0xa0, 0x00, 0x44, 0x44}},
    {0xe2, 13, {0x20, 0x20, 0x40, 0x40, 0x99, 0xa0, 0x00, 0xa0, 0x99, 0xa0, 0x00, 0xa0, 0x00}},
    {0xe3, 4, {0x00, 0x00, 0x22, 0x22}},
    {0xe4, 2, {0x44, 0x44}},
    {0xe5, 16, {0x0b, 0x93, 0xa0, 0xa0, 0x09, 0x91, 0xa0, 0xa0,
                0x0f, 0x97, 0xa0, 0xa0, 0x0d, 0x95, 0xa0, 0xa0}},
    {0xe6, 4, {0x00, 0x00, 0x22, 0x22}},
    {0xe7, 2, {0x44, 0x44}},
    {0xe8, 16, {0x0c, 0x94, 0xa0, 0xa0, 0x0a, 0x92, 0xa0, 0xa0,
                0x10, 0x98, 0xa0, 0xa0, 0x0e, 0x96, 0xa0, 0xa0}},
    {0xeb, 7, {0x00, 0x00, 0x4e, 0x4e, 0x00, 0x00, 0x00}},
    {0xec, 2, {0x02, 0x01}},
    {0xed, 16, {0xff, 0xa1, 0xbb, 0x29, 0x84, 0x56, 0x7f, 0xff,
                0xff, 0xf7, 0x65, 0x48, 0x92, 0xbb, 0x1a, 0xff}},
    {0xef, 6, {0x08, 0x08, 0x08, 0x45, 0x3f, 0x54}},
    {0xff, 5, {0x77, 0x01, 0x00, 0x00, 0x00}},
    {0x3a, 1, {0x50}},
};

void writePanelWord(uint16_t word) {
    // The first bit selects command (0) or parameter (1), followed by eight bits MSB first.
    for (uint16_t mask = 0x100; mask; mask >>= 1) {
        gpio_set_level(lcdData, (word & mask) != 0);
        delayMicroseconds(1);
        gpio_set_level(lcdClock, 1);
        delayMicroseconds(1);
        gpio_set_level(lcdClock, 0);
    }
}

void sendPanelCommand(const PanelCommand &entry) {
    gpio_set_level(lcdCs, 0);
    writePanelWord(entry.command);
    for (uint8_t index = 0; index < entry.length; ++index) {
        writePanelWord(0x100 | entry.data[index]);
    }
    delayMicroseconds(1);
    gpio_set_level(lcdCs, 1);
    delayMicroseconds(1);
}

bool initializePanel() {
    // Keep DVP inactive while its data pins are used for the one-time LCD SPI setup.
    if (!board::configureOutputs(board::cameraPwdn | board::cameraReset, board::cameraPwdn)) {
        Serial0.println("[LCD280] Could not place DVP camera in standby");
        return false;
    }
    delay(10);
    gpio_set_level(lcdCs, 1);
    gpio_set_level(lcdClock, 0);
    gpio_set_level(lcdData, 0);
    gpio_config_t config = {};
    config.pin_bit_mask = (1ULL << lcdCs) | (1ULL << lcdClock) | (1ULL << lcdData);
    config.mode = GPIO_MODE_OUTPUT;
    if (gpio_config(&config) != ESP_OK) {
        Serial0.println("[LCD280] GPIO setup failed");
        return false;
    }

    // EXIO0 is the only reset driver for both ST7701S and CST820. Reset them once,
    // before either device is initialized, and use the longer LCD timing for both.
    sharedResetReady = false;
    const bool resetAsserted = board::configureOutputs(board::touchReset, 0);
    if (resetAsserted) delay(20);
    const bool resetReleased = resetAsserted && board::setOutputs(board::touchReset, board::touchReset);
    if (!resetAsserted || !resetReleased) {
        Serial0.println("[LCD280/CST820] Shared EXIO0 reset failed");
        return false;
    }
    delay(120);
    sharedResetReady = true;
    Serial0.println("[LCD280/CST820] Shared EXIO0 reset: low 20 ms, release wait 120 ms");
    Serial0.println("[LCD280] ST7701S: RESET=EXIO0, CS=2, SCL=53, SDA=56");

    sendPanelCommand({0x11, 0, {}});
    delay(120);
    for (const auto &entry : panelInit) sendPanelCommand(entry);
    Serial0.printf("[LCD280] C0=%02X 00 (%d lines), C2.RTNI=%02X, C3=00, COLMOD=50, HTOTAL=%d\n",
                   panelHeight / 8 - 1, panelHeight, panelRtNi,
                   panelWidth + hsyncFrontPorch + hsyncPulseWidth + hsyncBackPorch);
    sendPanelCommand({0x29, 0, {}});
    delay(20);

    // No SPI transactions occur during RGB DMA operation. CS stays deselected while
    // GPIO53/56 are released so the camera can drive CAM_D7 and receive CAM_VSYNC.
    gpio_set_level(lcdCs, 1);
    const esp_err_t clockReleased = gpio_set_direction(lcdClock, GPIO_MODE_INPUT);
    const esp_err_t dataReleased = gpio_set_direction(lcdData, GPIO_MODE_INPUT);
    if (clockReleased != ESP_OK || dataReleased != ESP_OK) {
        Serial0.println("[LCD280] Could not release shared SPI pins for DVP");
        return false;
    }
    Serial0.println("[LCD280] SPI init sent; CS2 high, SCL/SDA released for DVP camera");
    return true;
}

volatile uint32_t irqs = 0;
volatile uint32_t touchIrqAtUs = 0;
uint32_t handledIrqs = 0;
bool contact = false;

#if NM_LCD_TOUCH_TASK
struct TapPoint {
    int16_t x;
    int16_t y;
    uint16_t rawX;
    uint16_t rawY;
};
TaskHandle_t touchTaskHandle = nullptr;
QueueHandle_t tapQueue = nullptr;
#endif

void ARDUINO_ISR_ATTR touchInterrupt() {
    touchIrqAtUs = micros();
    irqs = irqs + 1;
#if NM_LCD_TOUCH_TASK
    BaseType_t higherPriorityTaskWoken = pdFALSE;
    if (touchTaskHandle) vTaskNotifyGiveFromISR(touchTaskHandle, &higherPriorityTaskWoken);
    if (higherPriorityTaskWoken) portYIELD_FROM_ISR();
#endif
}

void logBacklightState() {
    uint8_t direction, output, input;
    if (!board::read(board::expander, 0x03, &direction, 1) ||
        !board::read(board::expander, 0x01, &output, 1) ||
        !board::read(board::expander, 0x00, &input, 1)) {
        Serial0.println("[LCD280] TCA9554 P4 readback failed");
        return;
    }
    Serial0.printf("[LCD280] P4 mode=%s latch=%u pin=%u\n",
                   (direction & board::lcdBacklight) ? "input" : "output",
                   unsigned(bool(output & board::lcdBacklight)),
                   unsigned(bool(input & board::lcdBacklight)));
}
}

namespace topboard {
const char *const name = "LCD-280-Module";
Arduino_GFX &display = lcd;

void checkSolidScanout(uint16_t expected) {
    const uint16_t *frame = lcd.getFramebuffer();
    unsigned badPixels = 0;
    for (int i = 0; i < panelWidth * panelHeight; ++i) {
        if (frame[i] != expected) ++badPixels;
    }
    Serial0.printf("[RGB DMA] FB expected=%04X first=%04X last=%04X mismatches=%u/%d\n",
                   expected, frame[0], frame[panelWidth * panelHeight - 1], badPixels, panelWidth * panelHeight);
    Serial0.printf("[RGB DMA] wire_mode=%u (1=16-bit) dma_bit_reverse=%u wire_bit_reverse=%u byte_swap=%u swizzle=%u\n",
                   LCD_CAM.lcd_misc.lcd_wire_mode, LCD_CAM.lcd_user.lcd_bit_order,
                   LCD_CAM.lcd_user.lcd_dout_bit_order, LCD_CAM.lcd_user.lcd_byte_order,
                   LCD_CAM.lcd_user.lcd_dout_byte_swizzle_enable);
    unsigned badRoutes = 0;
    for (unsigned bit = 0; bit < 16; ++bit) {
        const int pin = dataPins[bit];
        const uint32_t route = REG_READ(GPIO_FUNC0_OUT_SEL_CFG_REG + pin * 4);
        if ((route & GPIO_FUNC0_OUT_SEL_M) != LCD_DATA_OUT_PAD_OUT0_IDX + bit || (route & GPIO_FUNC0_OUT_INV_SEL_M)) {
            Serial0.printf("[RGB DMA] D%u GPIO%d route=%08lX\n", bit, pin, (unsigned long)route);
            ++badRoutes;
        }
        if (gpio_input_enable(static_cast<gpio_num_t>(pin)) != ESP_OK) return;
    }
    Serial0.printf("[RGB DMA] matrix mismatches=%u/16\n", badRoutes);
    if (gpio_input_enable(rgbDe) != ESP_OK) return;
    for (unsigned pattern = 0; pattern <= 16; ++pattern) {
        const uint16_t target = pattern < 16 ? uint16_t(1U << pattern) : expected;
        lcd.fillScreen(target);
        lcd.flush();
        // More than two frames at the configured 20 MHz pixel clock.
        delay(60);
        constexpr uint32_t deMask = 1UL << (rgbDe - 32);
        unsigned samples = 0, mismatches = 0;
        uint16_t alwaysHigh = 0xffff, everHigh = 0;
        const uint32_t start = micros();
        while (samples < 8192 && micros() - start < 100000) {
            if (!(REG_READ(GPIO_IN1_REG) & deMask)) continue;
            const uint32_t pads = REG_READ(GPIO_IN_REG);
            if (!(REG_READ(GPIO_IN1_REG) & deMask)) continue;
            const uint16_t word = ((pads >> 15) & 31) | (((pads >> 8) & 63) << 5) | (((pads >> 3) & 31) << 11);
            alwaysHigh &= word;
            everHigh |= word;
            if (word != target) ++mismatches;
            ++samples;
        }
        Serial0.printf("[RGB DMA] target=%04X DE-high samples=%u mismatches=%u AND=%04X OR=%04X\n",
                       target, samples, mismatches, alwaysHigh, everHigh);
    }
}

bool beginScopeProbe() {
    if (!board::setOutputs(board::lcdBacklight | board::touchReset, 0)) {
        Serial0.println("[LCD SCOPE] Could not turn off backlight and assert shared reset");
        return false;
    }
    sharedResetReady = false;
    for (const auto &signal : scopeSignals) {
        gpio_set_direction(signal.gpio, GPIO_MODE_INPUT);
        esp_rom_gpio_connect_out_signal(signal.gpio, SIG_GPIO_OUT_IDX, false, false);
    }
    Serial0.println("[LCD SCOPE] Backlight off, LCD/touch held in EXIO0 reset. Reset board to restore RGB scan.");
    Serial0.println("[LCD SCOPE] Select 1=VSYNC 2=HSYNC 3=DOTCLK 4=DE (10 Hz).");
    return true;
}

void updateScopeProbe() {
    for (unsigned budget = 16; budget && Serial0.available(); --budget) {
        const int key = Serial0.read();
        if (key < '1' || key > '4') continue;
        if (scopeSignal >= 0) gpio_set_direction(scopeSignals[scopeSignal].gpio, GPIO_MODE_INPUT);
        scopeSignal = key - '1';
        const auto &signal = scopeSignals[scopeSignal];
        gpio_set_level(signal.gpio, 0);
        gpio_set_direction(signal.gpio, GPIO_MODE_OUTPUT);
        scopeStartedAt = millis();
        Serial0.printf("[LCD SCOPE] %s GPIO%d -> FPC1 pin %u, 10 Hz, 50%% duty\n",
                       signal.name, int(signal.gpio), signal.fpcPin);
    }
    if (scopeSignal >= 0) {
        gpio_set_level(scopeSignals[scopeSignal].gpio, ((millis() - scopeStartedAt) / 50) & 1);
    }
}

bool beginDisplay() {
    if (!board::configureOutputs(board::lcdBacklight, 0)) {
        Serial0.println("[LCD280] TCA9554 P4 backlight setup failed");
        return false;
    }
    if (!initializePanel()) return false;
    if (!lcd.begin()) {
        Serial0.println("[LCD280] 480x640 RGB framebuffer init failed");
        return false;
    }
    lcd.fillScreen(0);
    lcd.flush();
    Serial0.printf("[LCD280] RGB framebuffer %dx%d, PCLK GPIO40=%d Hz, pclk_active_neg=%u\n",
                   lcd.width(), lcd.height(), pixelClockHz, unsigned(pixelClockActiveNeg));
    Serial0.printf("[LCD280] RGB DMA uses DRAM bounce buffers (%u lines each)\n",
                   unsigned(bounceBufferPixels / panelWidth));
    const bool enabled = board::setOutputs(board::lcdBacklight, board::lcdBacklight);
    if (!enabled) Serial0.println("[LCD280] TCA9554 P4 backlight enable failed");
    logBacklightState();
    return enabled;
}

void flushRect(int16_t x, int16_t y, int16_t width, int16_t height) {
    if (width <= 0 || height <= 0) return;
    if (x < 0) {
        width += x;
        x = 0;
    }
    if (y < 0) {
        height += y;
        y = 0;
    }
    if (x >= panelWidth || y >= panelHeight || width <= 0 || height <= 0) return;
    if (x + width > panelWidth) width = panelWidth - x;
    if (y + height > panelHeight) height = panelHeight - y;

    // RGB DMA scans continuously. Write back only the changed row band, not all 614400 bytes.
    uint16_t *const first = lcd.getFramebuffer() + y * panelWidth + x;
    const size_t bytes = (static_cast<size_t>(height - 1) * panelWidth + width) * sizeof(uint16_t);
    Cache_WriteBack_Addr(reinterpret_cast<uint32_t>(first), bytes);
}

bool readTap(uint32_t pending, uint32_t irqAtUs, int16_t &x, int16_t &y,
             uint16_t *rawXOutput, uint16_t *rawYOutput) {
    uint8_t sample[5];
    const uint32_t readStartedAt = micros();
    const bool readOk = board::read(touchAddress, 0x02, sample, sizeof(sample));
    const uint32_t i2cElapsedUs = micros() - readStartedAt;
    if (!readOk) {
        Serial0.printf("[CST820] IRQ=%lu touch read failed (0x15 reg 0x02), i2c=%lu us\n",
                       static_cast<unsigned long>(pending), static_cast<unsigned long>(i2cElapsedUs));
        return false;
    }
    const uint8_t fingers = sample[0] & 0x0f;
    const uint8_t event = sample[1] >> 6;
    if (fingers > 1) {
        // Palm/contact noise must not look like a release. Wait for all fingers to
        // leave before accepting another tap, and avoid flooding the serial log.
        contact = true;
        return false;
    }
    if (fingers != 1 || event == 1) {
        if (contact) {
            Serial0.printf("[CST820] IRQ=%lu release event=%u fingers=%u\n",
                           static_cast<unsigned long>(pending), event, fingers);
        }
        contact = false;
        return false;
    }
    // One physical contact produces exactly one tap. A release must be observed
    // before another tap is accepted, so holding a button cannot advance two pages.
    const bool newContact = !contact;
    contact = true;
    const uint16_t rawX = ((sample[1] & 0x0f) << 8) | sample[2];
    const uint16_t rawY = ((sample[3] & 0x0f) << 8) | sample[4];
    if (rawXOutput) *rawXOutput = rawX;
    if (rawYOutput) *rawYOutput = rawY;

    // Bilinear four-corner calibration. Raw X varies with the raw Y row on this
    // rotated module; both axes also extrapolate continuously to the screen edges.
    const float topRawY = (activeCalibration.y[0] + activeCalibration.y[1]) * 0.5f;
    const float bottomRawY = (activeCalibration.y[2] + activeCalibration.y[3]) * 0.5f;
    const float row = (rawY - bottomRawY) / (topRawY - bottomRawY);
    const float leftRawX = activeCalibration.x[2] + (activeCalibration.x[0] - activeCalibration.x[2]) * row;
    const float rightRawX = activeCalibration.x[3] + (activeCalibration.x[1] - activeCalibration.x[3]) * row;
    const float mappedX = touchScreenX[0] + (rawX - leftRawX) *
        (touchScreenX[1] - touchScreenX[0]) / (rightRawX - leftRawX);
    const float mappedY = touchScreenY[2] + (rawY - bottomRawY) *
        (touchScreenY[0] - touchScreenY[2]) / (topRawY - bottomRawY);
    const int calibratedX = static_cast<int>(mappedX);
    const int calibratedY = static_cast<int>(mappedY);
    const bool rawInBounds = rawX < touchRawWidth && rawY < touchRawHeight;

    // A valid edge contact must not be discarded just because calibration overshoots the panel.
    x = calibratedX < 0 ? 0 : calibratedX >= panelWidth ? panelWidth - 1 : calibratedX;
    y = calibratedY < 0 ? 0 : calibratedY >= panelHeight ? panelHeight - 1 : calibratedY;
#if NM_LCD_TOUCH_TRACE
    if (newContact) {
        const bool clamped = calibratedX != x || calibratedY != y;
        Serial0.printf("[CST820] IRQ=%lu %s raw=%u,%u mapped=%d,%d event=%u fingers=%u wake=%lu us i2c=%lu us\n",
                       static_cast<unsigned long>(pending),
                       !rawInBounds ? "out of bounds" : clamped ? "edge clamp" : "tap",
                       rawX, rawY, x, y, event, fingers,
                       static_cast<unsigned long>(readStartedAt - irqAtUs),
                       static_cast<unsigned long>(i2cElapsedUs));
    }
#else
    (void)irqAtUs;
#endif
    return newContact && rawInBounds;
}

#if NM_LCD_TOUCH_TASK
void touchTaskLoop(void *) {
    for (;;) {
        // The ISR only records time and wakes this task; Wire/I2C stays out of interrupt context.
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        const uint32_t pending = irqs;
        const uint32_t irqAtUs = touchIrqAtUs;
        TapPoint point;
        if (!readTap(pending, irqAtUs, point.x, point.y, &point.rawX, &point.rawY)) continue;
        if (xQueueSend(tapQueue, &point, 0) != pdTRUE) {
            TapPoint discarded;
            xQueueReceive(tapQueue, &discarded, 0);
            xQueueSend(tapQueue, &point, 0);
            Serial0.println("[CST820] Tap queue full; oldest point discarded");
        }
    }
}
#endif

bool beginTouch() {
    pinMode(touchIrq, INPUT_PULLUP);
    if (!sharedResetReady) {
        Serial0.println("[CST820] Shared EXIO0 reset was not completed by display startup");
        return false;
    }
    loadTouchCalibration();
    // The LCD startup already reset both devices and waited longer than CST820 requires.
    // Never toggle EXIO0 here: doing so would erase the initialized ST7701S registers.
    uint8_t chipId;
    const bool responds = board::read(touchAddress, 0xa7, &chipId, 1);
    if (responds) {
        Serial0.printf("[CST820] chip ID 0x%02X, IRQ GPIO%d level=%d; shared reset, no second reset\n",
                       chipId, touchIrq, digitalRead(touchIrq));
    } else {
        Serial0.println("[CST820] chip ID read failed at 0x15");
    }
    bool ready = responds;
#if NM_LCD_TOUCH_TASK
    if (ready && !tapQueue) tapQueue = xQueueCreate(8, sizeof(TapPoint));
    if (ready && tapQueue && !touchTaskHandle) {
        ready = xTaskCreate(touchTaskLoop, "CST820", 4096, nullptr, 3, &touchTaskHandle) == pdPASS;
    } else {
        ready = ready && tapQueue && touchTaskHandle;
    }
    if (!ready) Serial0.println("[CST820] Touch task or queue setup failed");
#endif
    if (ready) {
        attachInterrupt(touchIrq, touchInterrupt, FALLING);
        Serial0.println("[CST820] GPIO38 falling IRQ wakes immediate I2C read task");
    }
    return ready;
}

bool calibrateTouch(bool force) {
    if (!force && hasSavedCalibration) {
        Serial0.println("[CST820] Four-corner calibration already saved; hold BOOT at power-on to recalibrate");
        return true;
    }
    constexpr const char *cornerNames[] = {"TOP LEFT", "TOP RIGHT", "BOTTOM LEFT", "BOTTOM RIGHT"};
    TouchCalibration candidate = activeCalibration;
    candidate.magic = touchCalibrationMagic;
    for (unsigned index = 0; index < 4; ++index) {
        lcd.fillScreen(0x0000);
        lcd.setTextColor(0xffff);
        lcd.setTextSize(2);
        lcd.setCursor(138, 28);
        lcd.print("TOUCH CALIBRATION");
        lcd.setCursor(132, 62);
        lcd.printf("Tap target %u / 4", index + 1);
        lcd.setTextSize(1);
        lcd.setCursor(168, 94);
        lcd.print("Tap the corner crosshair");
        const int x = touchScreenX[index];
        const int y = touchScreenY[index];
        lcd.drawCircle(x, y, 20, 0xffff);
        lcd.drawCircle(x, y, 4, 0xffff);
        lcd.drawFastHLine(x - 24, y, 48, 0xffff);
        lcd.drawFastVLine(x, y - 24, 48, 0xffff);
        lcd.flush();
        discardPendingTap();
        Serial0.printf("[CST820 CAL] Tap %s (%u/4) screen=%d,%d\r\n",
                       cornerNames[index], index + 1, x, y);
        const uint32_t started = millis();
        for (;;) {
            int16_t mappedX, mappedY;
            uint16_t rawX, rawY;
            if (tap(mappedX, mappedY, &rawX, &rawY)) {
                candidate.x[index] = rawX;
                candidate.y[index] = rawY;
                Serial0.printf("[CST820 CAL] %s raw=%u,%u previous-map=%d,%d\r\n",
                               cornerNames[index], rawX, rawY, mappedX, mappedY);
                lcd.fillCircle(x, y, 18, 0x07e0);
                lcd.flush();
                delay(60);
                break;
            }
            if (millis() - started >= 60000) {
                Serial0.printf("[CST820 CAL] Timeout at %s; previous calibration retained\r\n", cornerNames[index]);
                return false;
            }
            delay(1);
        }
    }
    Serial0.printf("[CST820 CAL] Candidates TL=%u,%u TR=%u,%u BL=%u,%u BR=%u,%u\r\n",
                   candidate.x[0], candidate.y[0], candidate.x[1], candidate.y[1],
                   candidate.x[2], candidate.y[2], candidate.x[3], candidate.y[3]);
    if (!validCalibration(candidate)) {
        Serial0.println("[CST820 CAL] INVALID geometry; previous calibration retained");
        lcd.fillScreen(0x0000);
        lcd.setTextColor(0xf800);
        lcd.setTextSize(2);
        lcd.setCursor(102, 292);
        lcd.print("INVALID - RETRY");
        lcd.flush();
        delay(1500);
        return false;
    }
    if (!saveTouchCalibration(candidate)) {
        Serial0.println("[CST820 CAL] FLASH SAVE FAILED; previous calibration retained");
        return false;
    }
    activeCalibration = candidate;
    hasSavedCalibration = true;
    Serial0.printf("[CST820 CAL] SAVED TL=%u,%u TR=%u,%u BL=%u,%u BR=%u,%u\r\n",
                   candidate.x[0], candidate.y[0], candidate.x[1], candidate.y[1],
                   candidate.x[2], candidate.y[2], candidate.x[3], candidate.y[3]);
    lcd.fillScreen(0x0000);
    lcd.setTextColor(0x07e0);
    lcd.setTextSize(2);
    lcd.setCursor(138, 292);
    lcd.print("CALIBRATION SAVED");
    lcd.flush();
    delay(800);
    discardPendingTap();
    return true;
}

bool tap(int16_t &x, int16_t &y, uint16_t *rawX, uint16_t *rawY) {
#if NM_LCD_TOUCH_TASK
    TapPoint point;
    if (!tapQueue || xQueueReceive(tapQueue, &point, 0) != pdTRUE) return false;
    x = point.x;
    y = point.y;
    if (rawX) *rawX = point.rawX;
    if (rawY) *rawY = point.rawY;
    return true;
#else
    const uint32_t pending = irqs;
    if (pending == handledIrqs) return false;
    handledIrqs = pending;
    return readTap(pending, touchIrqAtUs, x, y, rawX, rawY);
#endif
}

void discardPendingTap() {
    handledIrqs = irqs;
    // Clear queued coordinates, but preserve the physical contact state until release.
    // Resetting contact here would let the same press activate a button on the next page.
#if NM_LCD_TOUCH_TASK
    if (tapQueue) xQueueReset(tapQueue);
#endif
}
}
