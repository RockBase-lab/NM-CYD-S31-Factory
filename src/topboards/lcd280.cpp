#include "../topboard.h"
#include "../board.h"

#include <display/Arduino_RGB_Display.h>

namespace {
constexpr int touchIrq = 38;
constexpr uint8_t touchAddress = 0x15;
constexpr int panelWidth = 480;
constexpr int panelHeight = 640;
Arduino_ESP32RGBPanel rgb(42, 45, 44, 40,
                        3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 15, 16, 17, 18, 19,
                        0, 10, 8, 20, 0, 2, 4, 16, 1, 20000000);
Arduino_RGB_Display lcd(panelWidth, panelHeight, &rgb, 0, false);
volatile uint32_t irqs = 0;
uint32_t handledIrqs = 0;
uint32_t lastContact = 0;
bool contact = false;

void ARDUINO_ISR_ATTR touchInterrupt() {
    irqs = irqs + 1;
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

bool beginDisplay() {
    if (!board::configureOutputs(board::lcdBacklight, 0)) {
        Serial0.println("[LCD280] TCA9554 P4 backlight setup failed");
        return false;
    }
    if (!lcd.begin()) return false;
    lcd.fillScreen(0);
    lcd.flush();
    const bool enabled = board::setOutputs(board::lcdBacklight, board::lcdBacklight);
    if (!enabled) Serial0.println("[LCD280] TCA9554 P4 backlight enable failed");
    logBacklightState();
    return enabled;
}

bool beginTouch() {
    pinMode(touchIrq, INPUT_PULLUP);
    const bool resetAsserted = board::configureOutputs(board::touchReset, 0);
    if (resetAsserted) delay(12);
    const bool resetReleased = board::setOutputs(board::touchReset, board::touchReset);
    if (!resetAsserted || !resetReleased) Serial0.println("[CST820] TCA9554 P0 reset failed");
    delay(55);
    attachInterrupt(touchIrq, touchInterrupt, FALLING);
    uint8_t chipId;
    const bool responds = board::read(touchAddress, 0xa7, &chipId, 1);
    if (responds) Serial0.printf("[CST820] chip ID 0x%02X\n", chipId);
    return responds && resetAsserted && resetReleased;
}

bool tap(int16_t &x, int16_t &y) {
    const uint32_t pending = irqs;
    if (pending == handledIrqs) return false;
    handledIrqs = pending;
    uint8_t sample[5];
    if (!board::read(touchAddress, 0x02, sample, sizeof(sample))) return false;
    if ((sample[0] & 0x0f) != 1 || (sample[1] >> 6) == 1) {
        contact = false;
        return false;
    }
    const uint32_t now = millis();
    const bool newContact = !contact || ((sample[1] >> 6) == 0 && now - lastContact >= 180);
    contact = true;
    lastContact = now;
    x = ((sample[1] & 0x0f) << 8) | sample[2];
    y = ((sample[3] & 0x0f) << 8) | sample[4];
    return newContact && x < panelWidth && y < panelHeight;
}

void discardPendingTap() {
    handledIrqs = irqs;
}
}
