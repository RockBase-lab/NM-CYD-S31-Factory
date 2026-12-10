#include "board.h"
#include "topboard.h"

namespace {
enum class Stage { Touch, Colors, Pass, TouchFail, ColorFail };

struct Rect {
    int left;
    int top;
    int width;
    int height;

    bool contains(int x, int y) const {
        return x >= left && x < left + width && y >= top && y < top + height;
    }
};

constexpr uint16_t background = 0x0863;
constexpr uint16_t tile = 0x1926;
constexpr uint16_t white = 0xffff;
constexpr uint16_t green = 0x07ab;
constexpr uint16_t red = 0xfa89;
constexpr int margin = 12;
constexpr uint32_t touchTimeoutMs = 30000;
constexpr uint8_t allCorners = 0x0f;

Arduino_GFX &lcd = topboard::display;
Stage stage = Stage::Touch;
bool displayReady = false;
uint8_t corners = 0;
uint32_t startedAt = 0;

Rect target(int index) {
    const int size = min(82, min(lcd.width(), lcd.height()) / 5);
    const int top = index & 2 ? lcd.height() - 56 - size : 46;
    const int left = index & 1 ? lcd.width() - margin - size : margin;
    return {left, top, size, size};
}

Rect action(int index, int total) {
    const int width = (lcd.width() - 2 * margin - (total - 1) * 8) / total;
    return {margin + index * (width + 8), lcd.height() - 47, width, 38};
}

void centered(Rect area, const char *caption, int size, uint16_t foreground = white) {
    const int textWidth = strlen(caption) * 6 * size;
    lcd.setTextSize(size);
    lcd.setTextColor(foreground);
    lcd.setCursor(area.left + (area.width - textWidth) / 2, area.top + (area.height - size * 8) / 2);
    lcd.print(caption);
}

void button(Rect area, const char *caption, uint16_t fill = tile) {
    lcd.fillRoundRect(area.left, area.top, area.width, area.height, 6, fill);
    centered(area, caption, 2);
}

void draw() {
    const int width = lcd.width();
    const int middle = lcd.height() / 2;
    lcd.fillScreen(background);
    centered({0, 4, width, 32}, topboard::name, 2);
    for (int index = 0; index < 4; ++index) {
        const char number[] = {char('1' + index), 0};
        button(target(index), number, corners & (1 << index) ? green : tile);
    }

    constexpr uint16_t swatches[] = {0xf800, 0x07e0, 0x001f, 0xffff, 0x0000};
    const int swatchWidth = (width - 2 * margin) / 5;
    const int swatchHeight = min(84, lcd.height() / 7);
    const int swatchTop = middle - swatchHeight / 2;
    for (int index = 0; index < 5; ++index) {
        lcd.fillRect(margin + index * swatchWidth, swatchTop, swatchWidth, swatchHeight, swatches[index]);
    }
    lcd.drawRect(margin, swatchTop, swatchWidth * 5, swatchHeight, white);

    const int inset = margin + target(0).width + 4;
    const Rect status = {inset, swatchTop + swatchHeight + 4, width - 2 * inset, 22};
    const int statusSize = status.width >= 204 ? 2 : 1;
    switch (stage) {
        case Stage::Touch:
            centered(action(0, 1), "Tap four targets", 2);
            break;
        case Stage::Colors:
            centered(status, "Check five colors", statusSize);
            button(action(0, 2), "FAIL");
            button(action(1, 2), "PASS");
            break;
        case Stage::Pass:
            centered(status, "TOPBOARD PASS", statusSize, green);
            button(action(0, 1), "Next module");
            break;
        case Stage::TouchFail:
            centered(status, "TOUCH TIMEOUT", statusSize, red);
            button(action(0, 1), "Retry");
            break;
        case Stage::ColorFail:
            centered(status, "COLOR FAIL", statusSize, red);
            button(action(0, 1), "Retry");
            break;
    }
    lcd.flush();
}

void start() {
    corners = 0;
    stage = Stage::Touch;
    startedAt = millis();
    topboard::discardPendingTap();
    Serial0.println("[TOPBOARD FACTORY] START");
    draw();
}

void onTap(int x, int y) {
    if (stage == Stage::Touch) {
        for (int index = 0; index < 4; ++index) {
            const uint8_t mask = 1 << index;
            const Rect visual = target(index);
            // Keep the visible target unchanged, but allow normal finger-placement error.
            const int hitLeft = max(0, visual.left - 32);
            const int hitTop = max(0, visual.top - 32);
            const int hitRight = min(static_cast<int>(lcd.width()), visual.left + visual.width + 32);
            const int hitBottom = min(static_cast<int>(lcd.height()), visual.top + visual.height + 32);
            const Rect hit = {hitLeft, hitTop, hitRight - hitLeft, hitBottom - hitTop};
            if (!hit.contains(x, y) || (corners & mask)) continue;
            corners |= mask;

            // Submit the green target before serial logging or any stage-transition redraw.
            const char number[] = {char('1' + index), 0};
            const uint32_t drawStartedAt = micros();
            button(visual, number, green);
            topboard::flushRect(visual.left, visual.top, visual.width, visual.height);
            const uint32_t localDrawUs = micros() - drawStartedAt;

            if (corners == allCorners) {
                stage = Stage::Colors;
                draw();
                Serial0.println("[TOPBOARD FACTORY] TOUCH PASS");
            }
            Serial0.printf("[TOPBOARD FACTORY] Touch target=%d x=%d y=%d local=%lu us\n",
                           index + 1, x, y, static_cast<unsigned long>(localDrawUs));
            return;
        }
        Serial0.printf("[TOPBOARD FACTORY] Touch x=%d y=%d no target\n", x, y);
    } else if (stage == Stage::Colors) {
        const bool passed = action(1, 2).contains(x, y);
        if (passed || action(0, 2).contains(x, y)) {
            stage = passed ? Stage::Pass : Stage::ColorFail;
            draw();
            Serial0.printf("[TOPBOARD FACTORY] COLOR %s / TOPBOARD %s\n",
                           passed ? "PASS" : "FAIL", passed ? "PASS" : "FAIL");
        }
    } else if (action(0, 1).contains(x, y)) {
        start();
    }
}
}

void setup() {
    Serial0.begin(115200, SERIAL_8N1, 59, 58);
    Serial0.printf("\n[TOPBOARD FACTORY] %s\n", topboard::name);
    if (!board::beginBus()) {
        Serial0.println("[TOPBOARD FACTORY] I2C SETUP FAIL / TOPBOARD FAIL");
        return;
    }
    displayReady = topboard::beginDisplay();
    if (!displayReady) {
        Serial0.println("[TOPBOARD FACTORY] DISPLAY INIT FAIL / TOPBOARD FAIL");
        return;
    }
    lcd.setTextWrap(false);
    if (!topboard::beginTouch()) Serial0.println("[TOPBOARD FACTORY] Touch startup check failed");
    start();
}

void loop() {
    if (displayReady) {
        if (stage == Stage::Touch && millis() - startedAt >= touchTimeoutMs) {
            stage = Stage::TouchFail;
            Serial0.printf("[TOPBOARD FACTORY] TOUCH TIMEOUT (mask 0x%02X) / TOPBOARD FAIL\n", unsigned(corners));
            draw();
            topboard::discardPendingTap();
        }
        int16_t x, y;
        if (topboard::tap(x, y)) onTap(x, y);
    }
    delay(1);
}
