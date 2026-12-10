#pragma once

#include <Arduino.h>

namespace checks {
struct Outcome {
    bool ok;
    char detail[128];
};

using AudioWaveformCallback = void (*)(const int16_t *stereo, size_t frames, unsigned block, unsigned totalBlocks);

Outcome battery();
Outcome sdCard();
Outcome speaker(AudioWaveformCallback waveform = nullptr);
Outcome buzzer();
Outcome aht20();

class ButtonCycle {
public:
    void reset(uint8_t pressed, uint32_t now);
    uint8_t update(uint8_t pressed, uint32_t now);
    bool debounceDue(uint32_t now) const;

private:
    uint8_t candidate_ = 0;
    uint8_t stable_ = 0;
    uint8_t armed_ = 0;
    uint8_t down_ = 0;
    uint8_t done_ = 0;
    uint32_t changedAt_ = 0;
};
}
