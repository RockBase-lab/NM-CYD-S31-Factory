#pragma once

#include <Arduino.h>

namespace board {
constexpr int sda = 0;
constexpr int scl = 1;
constexpr uint32_t i2cSpeed = 100000;
constexpr int expanderInterrupt = 39;
constexpr int boot = 61;
constexpr int batteryAdc = 43;
constexpr int batteryMinMv = 3300;
constexpr int batteryMaxMv = 4250;
constexpr uint8_t expander = 0x20;
constexpr uint8_t codec = 0x18;
constexpr uint8_t aht20 = 0x38;
constexpr uint8_t touchReset = 1 << 0;
constexpr uint8_t amplifier = 1 << 1;
constexpr uint8_t cameraPwdn = 1 << 2;
constexpr uint8_t cameraReset = 1 << 3;
constexpr uint8_t lcdBacklight = 1 << 4;
constexpr uint8_t batteryEnable = lcdBacklight;
constexpr uint8_t buzzer = 1 << 5;
constexpr uint8_t button1 = 1 << 6;
constexpr uint8_t button2 = 1 << 7;
constexpr uint8_t sideButtons = button1 | button2;
constexpr bool cameraUsesExio = true;

bool beginBus();
bool read(uint8_t address, uint8_t *data, size_t length);
bool read(uint8_t address, uint8_t reg, uint8_t *data, size_t length);
bool write(uint8_t address, const uint8_t *data, size_t length);
bool writeRegister(uint8_t address, uint8_t reg, uint8_t value);
bool configureOutputs(uint8_t mask, uint8_t levels, uint8_t address = expander);
bool setOutputs(uint8_t mask, uint8_t levels, uint8_t address = expander);
bool configureButtons();
bool readButtons(uint8_t &pressed);
bool writeRgb(uint32_t rgb);
}
