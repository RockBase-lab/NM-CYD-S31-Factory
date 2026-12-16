#include "board.h"

#include <Wire.h>
#include <driver/gpio.h>
#include <esp32-hal-rmt.h>

namespace board {
namespace {
constexpr uint8_t inputReg = 0x00;
constexpr uint8_t outputReg = 0x01;
constexpr uint8_t polarityReg = 0x02;
constexpr uint8_t directionReg = 0x03;

bool update(uint8_t reg, uint8_t mask, uint8_t levels, uint8_t address = expander) {
    uint8_t current;
    if (!read(address, reg, &current, 1)) return false;
    const uint8_t next = (current & ~mask) | (levels & mask);
    return current == next || writeRegister(address, reg, next);
}
}

bool beginBus() {
    // TCA9554 INT is an open-drain, active-low output.
    pinMode(expanderInterrupt, INPUT_PULLUP);
    Wire.setTimeOut(30);
    const bool started = Wire.begin(sda, scl, i2cSpeed);
    if (started) {
        // A power-on Input Port read releases any stale INT before other tests run.
        uint8_t inputs;
        read(expander, inputReg, &inputs, 1);
    }
    return started;
}

bool read(uint8_t address, uint8_t *data, size_t length) {
    if (Wire.requestFrom(address, length) != length) return false;
    return Wire.readBytes(data, length) == length;
}

bool read(uint8_t address, uint8_t reg, uint8_t *data, size_t length) {
    Wire.beginTransmission(address);
    Wire.write(reg);
    return Wire.endTransmission(false) == 0 && read(address, data, length);
}

bool write(uint8_t address, const uint8_t *data, size_t length) {
    Wire.beginTransmission(address);
    const bool buffered = Wire.write(data, length) == length;
    return Wire.endTransmission() == 0 && buffered;
}

bool writeRegister(uint8_t address, uint8_t reg, uint8_t value) {
    const uint8_t bytes[] = {reg, value};
    return write(address, bytes, sizeof(bytes));
}

bool configureOutputs(uint8_t mask, uint8_t levels, uint8_t address) {
    return setOutputs(mask, levels, address) && update(directionReg, mask, 0, address);
}

bool setOutputs(uint8_t mask, uint8_t levels, uint8_t address) {
    return update(outputReg, mask, levels, address);
}

bool configureButtons() {
    pinMode(boot, INPUT_PULLUP);
    if (!update(directionReg, sideButtons, sideButtons) || !update(polarityReg, sideButtons, 0)) return false;
    uint8_t inputs, directions, polarity;
    if (!read(expander, inputReg, &inputs, 1) || !read(expander, directionReg, &directions, 1) ||
        !read(expander, polarityReg, &polarity, 1)) return false;
    Serial0.printf("[TCA9554] input=0x%02X direction=0x%02X polarity=0x%02X | raw P6=%d P7=%d (0=pressed), INT GPIO%d=%d\r\n",
                   inputs, directions, polarity, (inputs >> 6) & 1, (inputs >> 7) & 1,
                   expanderInterrupt, digitalRead(expanderInterrupt));
    return (directions & sideButtons) == sideButtons && (polarity & sideButtons) == 0;
}

bool readButtons(uint8_t &pressed) {
    uint8_t inputs;
    // The Input Port read ACK also clears EXIO_INT. main logs GPIO39 after this
    // read, so every interrupt-driven sample verifies that INT returned high.
    if (!read(expander, inputReg, &inputs, 1)) return false;
    pressed = ((~inputs & sideButtons) >> 6) | (digitalRead(boot) == LOW ? 4 : 0);
    return true;
}

bool writeRgb(uint32_t rgb) {
    if (!Wire.end()) return false;
    pinMode(sda, INPUT_PULLUP);
    pinMode(scl, INPUT_PULLUP);
    bool sent = false;
    if (digitalRead(sda) && digitalRead(scl)) {
        gpio_set_level(static_cast<gpio_num_t>(scl), LOW);
        pinMode(scl, OUTPUT_OPEN_DRAIN);
        if (rmtInit(sda, RMT_TX_MODE, RMT_MEM_NUM_BLOCKS_1, 10000000)) {
            const uint32_t grb = ((rgb & 0x00ff00) << 8) | ((rgb & 0xff0000) >> 8) | (rgb & 0xff);
            rmt_data_t symbols[24] = {};
            for (unsigned index = 0; index < 24; ++index) {
                const bool high = grb & (1UL << (23 - index));
                symbols[index].level0 = 1;
                symbols[index].duration0 = high ? 8 : 4;
                symbols[index].level1 = 0;
                symbols[index].duration1 = high ? 4 : 8;
            }
            sent = rmtSetEOT(sda, LOW) && rmtWrite(sda, symbols, 24, 20);
            delayMicroseconds(300);
            rmtDeinit(sda);
        }
    }
    pinMode(sda, INPUT_PULLUP);
    pinMode(scl, INPUT_PULLUP);
    return beginBus() && sent;
}
}
