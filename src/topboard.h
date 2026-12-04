#pragma once

#include <Arduino_GFX.h>

namespace topboard {
extern const char *const name;
extern Arduino_GFX &display;
bool beginDisplay();
bool beginTouch();
bool tap(int16_t &x, int16_t &y);
void discardPendingTap();
}
