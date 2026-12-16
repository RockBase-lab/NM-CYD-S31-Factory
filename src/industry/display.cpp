#include "industry.h"
#include "pins.h"
#include "../board.h"

#include <Arduino_GFX_Library.h>
#include <Wire.h>
#include <atomic>

namespace industry {
namespace {
constexpr int width = 240;
constexpr int height = 320;
const SPISettings panelSpi(10000000, MSBFIRST, SPI_MODE0);

// This SPI bus drives the industry connector directly, including its bank-1 DC and CS.
class IndustryLcdBus final : public Arduino_DataBus {
public:
    bool begin(int32_t, int8_t) override {
        pinMode(pins::lcdCs, OUTPUT);
        digitalWrite(pins::lcdCs, HIGH);
        pinMode(pins::lcdDc, OUTPUT);
        return SPI.begin(pins::lcdSck, pins::lcdMiso, pins::lcdMosi);
    }

    void beginWrite() override {
        SPI.beginTransaction(panelSpi);
        digitalWrite(pins::lcdDc, HIGH);
        digitalWrite(pins::lcdCs, LOW);
    }

    void endWrite() override {
        digitalWrite(pins::lcdCs, HIGH);
        SPI.endTransaction();
    }

    void writeCommand(uint8_t command) override {
        digitalWrite(pins::lcdDc, LOW);
        SPI.transfer(command);
        digitalWrite(pins::lcdDc, HIGH);
    }

    void writeCommand16(uint16_t command) override {
        digitalWrite(pins::lcdDc, LOW);
        SPI.transfer16(command);
        digitalWrite(pins::lcdDc, HIGH);
    }

    void writeCommandBytes(uint8_t *data, uint32_t length) override {
        if (!length) return;
        digitalWrite(pins::lcdDc, LOW);
        SPI.writeBytes(data, length);
        digitalWrite(pins::lcdDc, HIGH);
    }

    void write(uint8_t value) override { SPI.transfer(value); }
    void write16(uint16_t value) override {
        SPI.transfer(value >> 8);
        SPI.transfer(value & 0xff);
    }
    void writeBytes(uint8_t *data, uint32_t length) override { SPI.writeBytes(data, length); }

    void writeRepeat(uint16_t color, uint32_t count) override {
        uint8_t row[width * 2];
        const uint32_t pixels = min(count, uint32_t(width));
        for (uint32_t i = 0; i < pixels; ++i) {
            row[2 * i] = color >> 8;
            row[2 * i + 1] = color & 0xff;
        }
        while (count) {
            const uint32_t chunk = min(count, pixels);
            SPI.writeBytes(row, chunk * 2);
            count -= chunk;
        }
    }

    void writePixels(uint16_t *data, uint32_t count) override {
        uint8_t row[width * 2];
        while (count) {
            const uint32_t chunk = min(count, uint32_t(width));
            for (uint32_t i = 0; i < chunk; ++i) {
                row[2 * i] = data[i] >> 8;
                row[2 * i + 1] = data[i] & 0xff;
            }
            SPI.writeBytes(row, chunk * 2);
            data += chunk;
            count -= chunk;
        }
    }
};

class IndustryST7789 : public Arduino_ST7789 {
public:
    using Arduino_ST7789::Arduino_ST7789;

    // Initialization is performed explicitly before the UI uses the drawing routines.
    void tftInit() override {}
};
}

IndustryLcdBus lcdBus;
IndustryST7789 panel(&lcdBus, GFX_NOT_DEFINED, 0, true, width, height);
Arduino_ST7789 &screen = panel;

namespace {
constexpr uint8_t touchAddress = 0x38;
constexpr uint8_t touchChipIdReg = 0xa3;
constexpr uint8_t ft6336ChipId = 0x64;
constexpr uint8_t touchStatusReg = 0x02;
std::atomic<uint32_t> touchEdges{0};
bool touchReady = false;
bool armed = false;
bool contact = false;
int lastX;
int lastY;
uint32_t lastPoll;
uint32_t lastTouchLog;
bool loggedContact = false;
bool touchReadFailed = false;
static_assert(std::atomic<uint32_t>::is_always_lock_free);

void ARDUINO_ISR_ATTR onTouchInterrupt() {
    touchEdges.fetch_add(1, std::memory_order_relaxed);
}

void bootDelay(uint32_t ms) {
    const uint32_t start = millis();
    while (millis() - start < ms) {
        delay(1);
    }
}

bool i2cResponds(uint8_t address) {
    Wire.beginTransmission(address);
    return Wire.endTransmission() == 0;
}

}

checks::Outcome lcd() {
    pinMode(pins::lcdBacklight, OUTPUT);
    digitalWrite(pins::lcdBacklight, LOW);
    pinMode(pins::lcdCs, OUTPUT);
    digitalWrite(pins::lcdCs, HIGH);
    pinMode(pins::lcdReset, OUTPUT);
    digitalWrite(pins::lcdReset, LOW);
    delay(20);
    digitalWrite(pins::lcdReset, HIGH);
    delay(120);
    if (!lcdBus.begin(10000000, SPI_MODE0)) return {false, "SPI pin setup failed"};
    lcdBus.sendCommand(0x11); // SLPOUT
    delay(120);
    lcdBus.beginWrite();
    lcdBus.writeC8D8(0x3a, 0x55); // COLMOD: RGB565
    lcdBus.endWrite();
    lcdBus.beginWrite();
    lcdBus.writeC8D8(0x36, 0x00); // MADCTL: portrait RGB
    lcdBus.endWrite();
    lcdBus.sendCommand(0x21);    // INVON
    constexpr uint16_t colors[] = {0xf800, 0x07e0, 0x001f, 0xffff, 0x0000};
    constexpr int barHeight = height / 5;
    for (int i = 0; i < 5; ++i) {
        lcdBus.beginWrite();
        lcdBus.writeC8D16D16(0x2a, 0, width - 1);
        lcdBus.writeC8D16D16(0x2b, i * barHeight, (i + 1) * barHeight - 1);
        lcdBus.writeCommand(0x2c);
        lcdBus.writeRepeat(colors[i], width * barHeight);
        lcdBus.endWrite();
    }
    lcdBus.sendCommand(0x29); // DISPON, after drawing the color bars
    delay(20);
    digitalWrite(pins::lcdBacklight, HIGH);
    // A hardware reset invalidates the drawing library's cached address window.
    screen.setRotation(0);
    screen.setTextWrap(false);
    return {true, "ST7789 240x320 direct SPI; five color bars sent"};
}

checks::Outcome beginTouch() {
    if (touchReady) detachInterrupt(pins::touchInterrupt);
    touchReady = false;
    armed = contact = loggedContact = touchReadFailed = false;
    Wire.setTimeOut(30);
    if (!Wire.begin(board::sda, board::scl, board::i2cSpeed)) return {false, "I2C setup failed on GPIO0/GPIO1"};
    constexpr uint8_t alternateExpander = 0x21;
    const bool primary = i2cResponds(board::expander);
    const bool alternate = i2cResponds(alternateExpander);
    if (primary == alternate) return {false, "Expected one TCA9554 at 0x20 or 0x21"};
    const uint8_t expanderAddress = primary ? board::expander : alternateExpander;
    Serial0.printf("[touch] TCA9554 at 0x%02X, resetting FT6336 via EXIO0\r\n", expanderAddress);
    if (!board::configureOutputs(board::touchReset, 0, expanderAddress)) {
        return {false, "Could not assert FT6336 reset on EXIO0"};
    }
    bootDelay(20);
    if (!board::setOutputs(board::touchReset, board::touchReset, expanderAddress)) {
        return {false, "Could not release FT6336 reset on EXIO0"};
    }
    bootDelay(200);

    uint8_t chipId;
    if (!board::read(touchAddress, touchChipIdReg, &chipId, 1)) {
        return {false, "FT6336 ID read failed at 0x38. Check FPC3 and AHT20 address conflict"};
    }
    if (chipId != ft6336ChipId) {
        checks::Outcome outcome{false, {}};
        snprintf(outcome.detail, sizeof(outcome.detail), "FT6336 expected ID 0x64, read 0x%02X. Check device at 0x38", chipId);
        return outcome;
    }

    pinMode(pins::touchInterrupt, INPUT_PULLUP);
    touchEdges.store(0, std::memory_order_relaxed);
    attachInterrupt(pins::touchInterrupt, onTouchInterrupt, FALLING);
    touchReady = true;
    return {true, "FT6336 ID 0x64"};
}

bool tap(int &x, int &y) {
    const uint32_t now = millis();
    if (!touchReady || now - lastPoll < 15) return false;
    lastPoll = now;
    uint8_t data[5];
    if (!board::read(touchAddress, touchStatusReg, data, sizeof(data))) {
        if (!touchReadFailed) {
            Serial0.printf("[touch] FT6336 report read failed, IRQ=%lu\r\n",
                           static_cast<unsigned long>(touchInterruptCount()));
            touchReadFailed = true;
        }
        armed = contact = false;
        return false;
    }
    if (touchReadFailed) {
        Serial0.println("[touch] FT6336 report read recovered");
        touchReadFailed = false;
    }
    const unsigned fingers = data[0] & 0x0f;
    const unsigned event = data[1] >> 6;
    const int rawX = ((data[1] & 0x0f) << 8) | data[2];
    const int rawY = ((data[3] & 0x0f) << 8) | data[4];
    if (!fingers || (fingers == 1 && event == 1)) {
        if (loggedContact) {
            Serial0.printf("[touch] UP IRQ=%lu GPIO38=%d\r\n",
                           static_cast<unsigned long>(touchInterruptCount()), digitalRead(pins::touchInterrupt));
            loggedContact = false;
        }
        armed = true;
        if (!contact) return false;
        contact = false;
        x = lastX;
        y = lastY;
        return true;
    }
    if (fingers <= 2 && event != 3 && (!loggedContact || now - lastTouchLog >= 200)) {
        Serial0.printf("[touch] %s raw x=%d y=%d fingers=%u IRQ=%lu GPIO38=%d%s\r\n",
                       loggedContact ? "MOVE" : "DOWN", rawX, rawY, fingers,
                       static_cast<unsigned long>(touchInterruptCount()), digitalRead(pins::touchInterrupt),
                       rawX >= width || rawY >= height ? " outside 240x320" : "");
        loggedContact = true;
        lastTouchLog = now;
    }
    if (fingers != 1 || event == 3) armed = false;
    lastX = rawX;
    lastY = rawY;
    contact = armed && lastX < width && lastY < height;
    return false;
}

uint32_t touchInterruptCount() { return touchEdges.load(std::memory_order_relaxed); }

void discardTouch() { armed = contact = false; }
}
