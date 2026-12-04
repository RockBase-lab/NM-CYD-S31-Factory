#pragma once

#include "checks.h"

namespace camera {
constexpr int previewWidth = 320;
constexpr int previewHeight = 240;

enum class Frame { Waiting, Ready, Error };
checks::Outcome start();
Frame preview(uint16_t *pixels, uint32_t *fingerprint = nullptr);
bool stop();
}
