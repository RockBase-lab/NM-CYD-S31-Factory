#pragma once

#include "../checks.h"

namespace industry {
checks::Outcome ethernet();
checks::Outcome ethernetAtSpeed(unsigned speed);
checks::Outcome lcd();
checks::Outcome beginTouch();
bool tap(int &x, int &y);
void discardTouch();
uint32_t touchInterruptCount();
void progress(const char *text);
checks::Outcome usb();
checks::Outcome can();
checks::Outcome rs485();
checks::Outcome canEcho();
checks::Outcome rs485Echo();
}
