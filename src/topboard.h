#pragma once

#include <Arduino_GFX.h>

namespace topboard {
extern const char *const name;
extern Arduino_GFX &display;
bool beginDisplay();
void checkSolidScanout(uint16_t expected);
bool beginScopeProbe();
void updateScopeProbe();
bool beginTouch();
bool calibrateTouch(bool force);
bool tap(int16_t &x, int16_t &y, uint16_t *rawX = nullptr, uint16_t *rawY = nullptr);
void discardPendingTap();
void flushRect(int16_t x, int16_t y, int16_t width, int16_t height);
}
