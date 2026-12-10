#include "board.h"
#include "camera.h"
#include "checks.h"

#include <atomic>

#ifndef NM_FACTORY_USE_LCD
#define NM_FACTORY_USE_LCD 0
#endif

#if NM_FACTORY_USE_LCD
#include "topboard.h"

#include <esp_heap_caps.h>
#endif

namespace {
enum class Test { Rgb, Battery, Sd, Camera, Buttons, Speaker, Buzzer, Aht20 };
enum class Verdict { Pending, Pass, Fail, Skipped };
enum class Stage { Ready, Active, Confirm, Result };

struct TestInfo {
    const char *name;
    const char *instructions;
};
constexpr TestInfo tests[] = {
    {"WS2812", "Watch red, green, blue, white and off."},
    {"Battery voltage", "Connect the charged fixture battery."},
    {"microSD / 4-bit", "Insert FAT32 card with NM_S31.TXT."},
#if NM_FACTORY_USE_LCD
    {"DVP camera", "Move a target. Check the live preview for color and motion."},
#else
    {"DVP camera", "Capturing three frames. Inspect the serial results."},
#endif
    {"Board buttons", "Press and release P6, P7 and BOOT individually."},
    {"Speaker / mic", "Hear two tones, speak for 2 s, then hear your voice."},
    {"Buzzer", "Listen for two 650 ms beeps. Loudness is hardware-fixed."},
    {"AHT20", "Keep the sensor at room conditions."},
};
constexpr int count = sizeof(tests) / sizeof(tests[0]);
static_assert(count == static_cast<int>(Test::Aht20) + 1);
constexpr const char *ledColors[] = {"RED", "GREEN", "BLUE", "WHITE", "OFF"};
constexpr uint32_t resultRed = 0x080000;
constexpr uint32_t resultGreen = 0x000800;
uint32_t resultLedColor = UINT32_MAX;
Stage stage = Stage::Ready;
Verdict verdicts[count] = {};
int selected = 0;
checks::Outcome outcome = {};
uint32_t started = 0;
uint32_t nextUpdate = 0;
uint32_t lastFrameAt = 0;
unsigned frames = 0;
unsigned colorStep = 0;
uint8_t buttonsDone = 0;
checks::ButtonCycle buttonCycle;
std::atomic<uint32_t> buttonReadPending{0};
std::atomic<uint32_t> expanderInterrupts{0};
std::atomic<uint32_t> bootInterrupts{0};
static_assert(std::atomic<uint32_t>::is_always_lock_free);
bool buttonInterruptsAttached = false;

Test test() { return static_cast<Test>(selected); }

void ARDUINO_ISR_ATTR signalExpanderChange() {
    expanderInterrupts.fetch_add(1, std::memory_order_relaxed);
    buttonReadPending.store(1, std::memory_order_relaxed);
}

void ARDUINO_ISR_ATTR signalBootChange() {
    bootInterrupts.fetch_add(1, std::memory_order_relaxed);
    buttonReadPending.store(1, std::memory_order_relaxed);
}

const char *tag(Verdict value) {
    switch (value) {
        case Verdict::Pending: return "PENDING";
        case Verdict::Pass: return "PASS";
        case Verdict::Fail: return "FAIL";
        case Verdict::Skipped: return "SKIP";
    }
    return "PENDING";
}

int passedCount() {
    int total = 0;
    for (Verdict verdict : verdicts) total += verdict == Verdict::Pass;
    return total;
}

void updateResultLed() {
    uint32_t color = passedCount() == count ? resultGreen : 0;
    for (Verdict verdict : verdicts) {
        if (verdict == Verdict::Fail) {
            color = resultRed;
            break;
        }
    }
    if (color == resultLedColor) return;
    if (board::writeRgb(color)) {
        resultLedColor = color;
    } else {
        Serial0.println("[WS2812] Could not update board result indicator");
    }
}

void resetResults() {
    for (Verdict &verdict : verdicts) verdict = Verdict::Pending;
    updateResultLed();
    selected = 0;
    stage = Stage::Ready;
    Serial0.println("[BASE FACTORY] NEW BOARD");
}

#if NM_FACTORY_USE_LCD
enum class Screen { Overview, Test };
constexpr uint16_t background = 0x0863;
constexpr uint16_t tile = 0x1926;
constexpr uint16_t textColor = 0xffff;
constexpr uint16_t secondary = 0xbdf7;
constexpr uint16_t accent = 0x053f;
constexpr uint16_t green = 0x07ab;
constexpr uint16_t red = 0xfa89;
constexpr int margin = 22;
constexpr int rowHeight = 46;
constexpr int firstRow = 123;
constexpr int actionHeight = 56;

Arduino_GFX &lcd = topboard::display;
Screen screen = Screen::Overview;
bool displayReady = false;
uint16_t *pixels = nullptr;

struct Rect {
    int left;
    int top;
    int width;
    int height;
    bool contains(int x, int y) const {
        return x >= left && y >= top && x < left + width && y < top + height;
    }
};

int usableWidth() { return lcd.width() - 2 * margin; }
int footer() { return lcd.height() - margin - actionHeight; }

Rect action(int index, int total = 1) {
    const int width = (usableWidth() - (total - 1) * 10) / total;
    return {margin + index * (width + 10), footer(), width, actionHeight};
}

Rect actionHit(int index, int total = 1) {
    Rect hit = action(index, total);
    // The calibrated bottom edge reaches y=621 while the visible buttons end at
    // y=617. Extend only the outer edges, preserving dead zones between buttons.
    hit.top -= 12;
    hit.height = lcd.height() - hit.top;
    if (index == 0) {
        hit.width += hit.left;
        hit.left = 0;
    }
    if (index == total - 1) hit.width = lcd.width() - hit.left;
    return hit;
}

void label(int x, int y, const char *value, int size = 2, uint16_t color = textColor) {
    lcd.setTextSize(size);
    lcd.setTextColor(color);
    lcd.setCursor(x, y);
    lcd.print(value);
}

void paragraph(int x, int y, const char *value, uint16_t color = secondary) {
    const int capacity = (lcd.width() - margin - x) / 12;
    while (*value && capacity > 0) {
        int length = min(capacity, int(strlen(value)));
        if (value[length] && value[length] != ' ') {
            int wordEnd = length;
            while (wordEnd > 0 && value[wordEnd] != ' ') --wordEnd;
            if (wordEnd > 0) length = wordEnd;
        }
        char line[64];
        length = min(length, int(sizeof(line) - 1));
        memcpy(line, value, length);
        line[length] = 0;
        label(x, y, line, 2, color);
        value += length;
        while (*value == ' ') ++value;
        y += 23;
    }
}

void button(Rect bounds, const char *caption, uint16_t color = tile) {
    lcd.fillRoundRect(bounds.left, bounds.top, bounds.width, bounds.height, 9, color);
    const int width = strlen(caption) * 12;
    label(bounds.left + (bounds.width - width) / 2, bounds.top + (bounds.height - 16) / 2, caption);
}

void header(const char *title) {
    lcd.fillScreen(background);
    label(margin, 23, topboard::name, 2, secondary);
    label(margin, 52, title, 3);
}

void drawOverview() {
    header("Factory results");
    char progress[40];
    const int completed = passedCount();
    snprintf(progress, sizeof(progress), completed == count ? "BOARD PASS  %d / %d" : "%d / %d complete", completed, count);
    label(margin, 96, progress, 2, completed == count ? green : secondary);
    for (int index = 0; index < count; ++index) {
        const int top = firstRow + index * rowHeight;
        lcd.fillRoundRect(margin, top, usableWidth(), rowHeight - 5, 6, tile);
        label(margin + 12, top + 13, tests[index].name);
        const Verdict verdict = verdicts[index];
        const uint16_t color = verdict == Verdict::Pass ? green : verdict == Verdict::Fail ? red : secondary;
        label(lcd.width() - margin - 102, top + 13, tag(verdict), 2, color);
    }
    if (completed < count) button(action(0, 2), "Run next", accent);
    button(action(1, 2), "New board");
}

void drawTest() {
    header(tests[selected].name);
    char indexText[24];
    snprintf(indexText, sizeof(indexText), "TEST %d / %d", selected + 1, count);
    label(margin, 96, indexText, 2, secondary);
    paragraph(margin, 137, tests[selected].instructions);
    if (stage == Stage::Ready) {
        button(action(0, 2), "Overview");
        button(action(1, 2), "Start", accent);
    } else if (stage == Stage::Active && test() == Test::Buttons) {
        constexpr const char *names[] = {"EXIO P6", "EXIO P7", "BOOT GPIO61"};
        for (int index = 0; index < 3; ++index) {
            label(margin, 235 + index * 45, names[index]);
            const bool done = buttonsDone & (1 << index);
            label(lcd.width() - margin - 120, 235 + index * 45, done ? "OK" : "WAIT", 2, done ? green : secondary);
        }
        button(action(0), "Cancel");
    } else if (stage == Stage::Active && test() == Test::Camera) {
        paragraph(margin, 197, outcome.detail);
        button(action(0), "Cancel");
    } else if (stage == Stage::Active && test() == Test::Rgb) {
        constexpr uint16_t colors[] = {0xf800, 0x07e0, 0x001f, 0xffff, 0x0000};
        if (colorStep < 5) {
            lcd.fillRect(margin, 220, usableWidth(), 82, colors[colorStep]);
            label(margin, 321, ledColors[colorStep], 3);
        }
    } else if (stage == Stage::Confirm) {
        if (test() != Test::Camera) paragraph(margin, 218, outcome.detail);
        else label(margin, 213, "Is the live image correct?");
        button(action(0, 3), "Fail");
        button(action(1, 3), "Retry");
        button(action(2, 3), "Pass", green);
    } else if (stage == Stage::Result) {
        const bool passed = verdicts[selected] == Verdict::Pass;
        label(margin, 223, tag(verdicts[selected]), 4, passed ? green : red);
        paragraph(margin, 280, outcome.detail);
        button(action(0, 3), "Overview");
        button(action(1, 3), "Retry");
        button(action(2, 3), selected + 1 < count ? "Next" : "Finish", accent);
    } else {
        label(margin, 225, "Testing...");
    }
}

void draw() {
    switch (screen) {
        case Screen::Overview: drawOverview(); break;
        case Screen::Test: drawTest(); break;
    }
    lcd.flush();
}

void showMicWaveform(const int16_t *stereo, size_t frames, unsigned block, unsigned totalBlocks) {
    constexpr int waveTop = 220;
    constexpr int waveHeight = 240;
    constexpr int waveCenter = waveTop + waveHeight / 2;
    constexpr int fullScale = 4096;
    if (block == 0) {
        header("Microphone recording");
        label(margin, 112, "Speak now - live input waveform", 2, secondary);
        lcd.drawRect(margin, waveTop, usableWidth(), waveHeight, secondary);
        lcd.drawFastHLine(margin, waveCenter, usableWidth(), tile);
        label(margin, 486, "Recording 2 seconds, then replay at 8x", 2, secondary);
        lcd.flush();
    }
    int16_t lowest = INT16_MAX;
    int16_t highest = INT16_MIN;
    for (size_t frame = 0; frame < frames; ++frame) {
        lowest = min(lowest, min(stereo[2 * frame], stereo[2 * frame + 1]));
        highest = max(highest, max(stereo[2 * frame], stereo[2 * frame + 1]));
    }
    const int x = margin + int(block * usableWidth() / totalBlocks);
    const int upper = waveCenter - int(highest) * (waveHeight / 2 - 4) / fullScale;
    const int lower = waveCenter - int(lowest) * (waveHeight / 2 - 4) / fullScale;
    const int top = constrain(min(upper, lower), waveTop + 2, waveTop + waveHeight - 3);
    const int bottom = constrain(max(upper, lower), waveTop + 2, waveTop + waveHeight - 3);
    lcd.drawFastVLine(x, top, bottom - top + 1, green);
    topboard::flushRect(x, waveTop, 1, waveHeight);
}
#endif

void finish(Verdict verdict, checks::Outcome result) {
    if (buttonInterruptsAttached) {
        detachInterrupt(board::expanderInterrupt);
        detachInterrupt(board::boot);
        buttonInterruptsAttached = false;
    }
    if (test() == Test::Rgb) {
        if (board::writeRgb(0)) {
            resultLedColor = 0;
        } else {
            resultLedColor = UINT32_MAX;
            verdict = Verdict::Fail;
            result = {false, "Could not turn off WS2812 on exit"};
        }
    }
    if (test() == Test::Camera && !camera::stop()) {
        verdict = Verdict::Fail;
        result = {false, "DVP cleanup failed. Retry or restart."};
    }
    outcome = result;
    verdicts[selected] = verdict;
    stage = Stage::Result;
    Serial0.printf("[FACTORY] %s %s | %s | %lu ms\r\n", tests[selected].name, tag(verdict),
                   outcome.detail, static_cast<unsigned long>(millis() - started));
    updateResultLed();
#if NM_FACTORY_USE_LCD
    draw();
    topboard::discardPendingTap();
#endif
}

void automatic(checks::Outcome result) {
    finish(result.ok ? Verdict::Pass : Verdict::Fail, result);
}

void confirm(checks::Outcome result) {
    if (!result.ok) {
        finish(Verdict::Fail, result);
        return;
    }
    outcome = result;
    stage = Stage::Confirm;
#if NM_FACTORY_USE_LCD
    draw();
    topboard::discardPendingTap();
#else
    Serial0.printf("[FACTORY] %s. Enter pass, fail or skip.\r\n", outcome.detail);
#endif
}

void beginTest() {
    verdicts[selected] = Verdict::Pending;
    if (test() != Test::Rgb) updateResultLed();
    outcome = {};
    stage = Stage::Active;
    started = millis();
    nextUpdate = started;
    colorStep = 0;
    buttonsDone = 0;
    frames = 0;
    Serial0.printf("[FACTORY] START %d/%d | %s\r\n", selected + 1, count, tests[selected].name);
#if NM_FACTORY_USE_LCD
    draw();
#else
    Serial0.println(tests[selected].instructions);
#endif
    switch (test()) {
        case Test::Rgb: break;
        case Test::Battery: automatic(checks::battery()); break;
        case Test::Sd: automatic(checks::sdCard()); break;
        case Test::Camera:
#if NM_FACTORY_USE_LCD
            if (!pixels) pixels = static_cast<uint16_t *>(
                heap_caps_malloc(camera::previewWidth * camera::previewHeight * sizeof(uint16_t),
                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (!pixels) {
                finish(Verdict::Fail, {false, "No PSRAM for preview"});
                break;
            }
#endif
            outcome = camera::start();
            if (!outcome.ok) {
                finish(Verdict::Fail, outcome);
                break;
            }
            lastFrameAt = millis();
#if NM_FACTORY_USE_LCD
            draw();
#else
            Serial0.println(outcome.detail);
#endif
            break;
        case Test::Buttons: {
            if (!board::configureButtons()) {
                finish(Verdict::Fail, {false, "TCA9554 P6/P7 setup failed"});
                break;
            }
            buttonReadPending.store(0, std::memory_order_relaxed);
            expanderInterrupts.store(0, std::memory_order_relaxed);
            bootInterrupts.store(0, std::memory_order_relaxed);
            attachInterrupt(board::expanderInterrupt, signalExpanderChange, FALLING);
            attachInterrupt(board::boot, signalBootChange, CHANGE);
            buttonInterruptsAttached = true;
            uint8_t pressed;
            if (!board::readButtons(pressed)) {
                finish(Verdict::Fail, {false, "TCA9554 P6/P7 read failed"});
                break;
            }
            buttonCycle.reset(pressed, millis());
            Serial0.printf("[BUTTONS] Initial pressed=0x%02X, EXIO_INT GPIO39=%d, BOOT GPIO61=%d\n",
                           pressed, digitalRead(board::expanderInterrupt), digitalRead(board::boot));
            Serial0.println("[BUTTONS] EXIO_INT falling + BOOT change interrupts; no periodic input polling");
#if !NM_FACTORY_USE_LCD
            Serial0.println("[BUTTONS] 30 seconds. Press and release P6, P7 and BOOT. Enter skip if unavailable.");
#endif
            break;
        }
        case Test::Speaker:
#if NM_FACTORY_USE_LCD
            confirm(checks::speaker(showMicWaveform));
#else
            confirm(checks::speaker());
#endif
            break;
        case Test::Buzzer: confirm(checks::buzzer()); break;
        case Test::Aht20: automatic(checks::aht20()); break;
    }
}

void updateRgb(uint32_t now) {
    constexpr uint32_t colors[] = {resultRed, resultGreen, 0x000008, 0x040404, 0};
    if (int32_t(now - nextUpdate) < 0) return;
    if (colorStep == sizeof(colors) / sizeof(colors[0])) {
        confirm({true, "Confirm red, green, blue, white and off"});
        return;
    }
#if NM_FACTORY_USE_LCD
    draw();
#else
    Serial0.printf("[WS2812] %s\r\n", ledColors[colorStep]);
#endif
    if (!board::writeRgb(colors[colorStep])) {
        finish(Verdict::Fail, {false, "GPIO0 bus handoff or WS2812 frame failed"});
        return;
    }
    ++colorStep;
    nextUpdate = millis() + 850;
}

void updateButtons(uint32_t now) {
    const bool signaled = buttonReadPending.exchange(0, std::memory_order_relaxed) != 0;
    uint8_t done = buttonsDone;
    if (signaled || buttonCycle.debounceDue(now)) {
        uint8_t pressed;
        if (!board::readButtons(pressed)) {
            finish(Verdict::Fail, {false, "TCA9554 input read failed"});
            return;
        }
        now = millis();
        done = buttonCycle.update(pressed, now);
        Serial0.printf("[BUTTONS] Sample pressed=0x%02X done=0x%02X EXIO_INT=%d IRQ exio=%lu boot=%lu\n",
                       pressed, done, digitalRead(board::expanderInterrupt),
                       static_cast<unsigned long>(expanderInterrupts.load(std::memory_order_relaxed)),
                       static_cast<unsigned long>(bootInterrupts.load(std::memory_order_relaxed)));
    }
    if (done == 7) {
        finish(Verdict::Pass, {true, "All three buttons pressed and released"});
    } else if (now - started >= 30000) {
        Serial0.printf("[BUTTONS] Timeout IRQ exio=%lu boot=%lu, EXIO_INT=%d\n",
                       static_cast<unsigned long>(expanderInterrupts.load(std::memory_order_relaxed)),
                       static_cast<unsigned long>(bootInterrupts.load(std::memory_order_relaxed)),
                       digitalRead(board::expanderInterrupt));
        char detail[96];
        snprintf(detail, sizeof(detail), "Timed out. P6 %s, P7 %s, BOOT %s",
                 done & 1 ? "OK" : "WAIT", done & 2 ? "OK" : "WAIT", done & 4 ? "OK" : "WAIT");
        checks::Outcome result = {false, {}};
        snprintf(result.detail, sizeof(result.detail), "%s", detail);
        finish(Verdict::Fail, result);
    } else if (done != buttonsDone) {
        buttonsDone = done;
#if NM_FACTORY_USE_LCD
        draw();
#else
        Serial0.printf("[BUTTONS] P6 %s / P7 %s / BOOT %s\r\n",
                       done & 1 ? "OK" : "WAIT", done & 2 ? "OK" : "WAIT", done & 4 ? "OK" : "WAIT");
#endif
    }
}

void updateCamera() {
    uint32_t fingerprint = 0;
#if NM_FACTORY_USE_LCD
    const camera::Frame frame = camera::preview(pixels, &fingerprint);
#else
    const camera::Frame frame = camera::preview(nullptr, &fingerprint);
#endif
    const uint32_t now = millis();
    if (frame == camera::Frame::Error || now - lastFrameAt >= 3000) {
        finish(Verdict::Fail, {false, "DVP frames stopped or could not be read"});
        return;
    }
    if (frame != camera::Frame::Ready) return;
    lastFrameAt = now;
#if NM_FACTORY_USE_LCD
    ++frames;
    if (frames == 3) confirm(outcome);
    if (frames <= 3 || frames % 60 == 0) {
        Serial0.printf("[DVP] Preview frame %u checksum=%08lX\r\n", frames,
                       static_cast<unsigned long>(fingerprint));
    }
    const int previewX = (lcd.width() - camera::previewWidth) / 2;
    lcd.draw16bitRGBBitmap(previewX, 253, pixels, camera::previewWidth, camera::previewHeight);
    topboard::flushRect(previewX, 253, camera::previewWidth, camera::previewHeight);
#else
    Serial0.printf("[DVP] Frame %u/3 checksum=%08lX\r\n",
                   ++frames, static_cast<unsigned long>(fingerprint));
    if (frames == 3) finish(Verdict::Pass, {true, "DVP stream: 3 valid frames; image quality untested"});
#endif
}

void updateTest() {
    if (test() == Test::Camera && (stage == Stage::Active || stage == Stage::Confirm)) updateCamera();
    else if (stage == Stage::Active && test() == Test::Rgb) updateRgb(millis());
    else if (stage == Stage::Active && test() == Test::Buttons) updateButtons(millis());
}

#if NM_FACTORY_USE_LCD
bool scopeProbeActive = false;

void selectTest(int index) {
    selected = index;
    screen = Screen::Test;
    stage = Stage::Ready;
    Serial0.printf("[UI] SELECT %d/%d | %s\n", selected + 1, count, tests[selected].name);
    draw();
}

void overview() {
    screen = Screen::Overview;
    draw();
}

void onTap(int x, int y) {
    Serial0.printf("[UI] TAP x=%d y=%d screen=%s stage=%d test=%d\n", x, y,
                   screen == Screen::Overview ? "overview" : "test",
                   static_cast<int>(stage), selected + 1);
    if (screen == Screen::Overview) {
        if (actionHit(1, 2).contains(x, y)) {
            resetResults();
            draw();
        } else if (actionHit(0, 2).contains(x, y)) {
            for (int index = 0; index < count; ++index) {
                if (verdicts[index] == Verdict::Pending || verdicts[index] == Verdict::Fail) {
                    selectTest(index);
                    break;
                }
            }
        } else if (x >= margin && x < lcd.width() - margin && y >= firstRow && y < firstRow + count * rowHeight) {
            selectTest((y - firstRow) / rowHeight);
        }
    } else if (screen == Screen::Test) {
        if (stage == Stage::Ready) {
            if (actionHit(0, 2).contains(x, y)) overview();
            else if (actionHit(1, 2).contains(x, y)) beginTest();
        } else if (stage == Stage::Active) {
            if ((test() == Test::Buttons || test() == Test::Camera) && actionHit(0).contains(x, y)) {
                finish(Verdict::Fail, {false, "Test cancelled"});
            }
        } else {
            if (actionHit(1, 3).contains(x, y)) {
                beginTest();
            } else if (stage == Stage::Confirm) {
                if (actionHit(0, 3).contains(x, y)) finish(Verdict::Fail, {false, "Operator marked as failed"});
                else if (actionHit(2, 3).contains(x, y)) finish(Verdict::Pass, {true, "Confirmed by operator"});
            } else {
                if (actionHit(0, 3).contains(x, y)) overview();
                else if (actionHit(2, 3).contains(x, y)) {
                    if (selected + 1 < count) selectTest(selected + 1);
                    else overview();
                }
            }
        }
    }
}
#else
bool suiteRunning = false;

void showResults() {
    for (int index = 0; index < count; ++index) {
        const char *result = tag(verdicts[index]);
        if (index == selected && stage == Stage::Active) result = "RUNNING";
        if (index == selected && stage == Stage::Confirm) result = "CONFIRM";
        Serial0.printf("%d  %-17s %s\r\n", index + 1, tests[index].name, result);
    }
    const int passed = passedCount();
    Serial0.printf("%d/%d passed%s\r\n", passed, count, passed == count ? " | BOARD PASS" : "");
}

void showHelp() {
    Serial0.println("help | list | run <1-8> | run all | next | retry | pass | fail | skip | cancel | new");
}

void showPromptIfReady() {
    if (stage != Stage::Active && (!suiteRunning || stage == Stage::Confirm)) {
        Serial0.print("factory> ");
    }
}

void advanceSuite() {
    if (!suiteRunning || stage != Stage::Result) return;
    if (selected + 1 < count) {
        ++selected;
        beginTest();
    } else {
        suiteRunning = false;
        Serial0.println("[FACTORY] ALL TESTS FINISHED");
        showResults();
    }
}

void onCommand(const char *command) {
    if (strcmp(command, "help") == 0) {
        showHelp();
    } else if (strcmp(command, "list") == 0) {
        showResults();
    } else if (strcmp(command, "cancel") == 0 &&
               (suiteRunning || stage == Stage::Active || stage == Stage::Confirm)) {
        const bool cancelledSuite = suiteRunning;
        suiteRunning = false;
        if (stage == Stage::Active || stage == Stage::Confirm) {
            finish(Verdict::Skipped, {false, "Test cancelled"});
        }
        if (cancelledSuite) {
            Serial0.println("[FACTORY] SUITE CANCELLED");
            showResults();
        }
    } else if (strcmp(command, "skip") == 0 &&
               (stage == Stage::Confirm || (stage == Stage::Active && test() == Test::Buttons))) {
        finish(Verdict::Skipped, {false, "Operator check skipped"});
    } else if (strcmp(command, "pass") == 0 || strcmp(command, "fail") == 0) {
        if (stage != Stage::Confirm) {
            Serial0.println("No test is awaiting an operator verdict.");
            return;
        }
        const bool passed = command[0] == 'p';
        finish(passed ? Verdict::Pass : Verdict::Fail,
               passed ? checks::Outcome{true, "Confirmed by operator"}
                      : checks::Outcome{false, "Operator marked as failed"});
    } else if (strcmp(command, "retry") == 0 && (stage == Stage::Confirm || stage == Stage::Result)) {
        beginTest();
    } else if (suiteRunning || stage == Stage::Active || stage == Stage::Confirm) {
        Serial0.println("Test in progress. Follow the current prompt or enter cancel.");
    } else if (strcmp(command, "new") == 0) {
        resetResults();
        showResults();
    } else if (strcmp(command, "run all") == 0) {
        resetResults();
        suiteRunning = true;
        Serial0.println("[FACTORY] ALL TESTS START");
        beginTest();
    } else if (strcmp(command, "next") == 0) {
        for (int index = 0; index < count; ++index) {
            if (verdicts[index] == Verdict::Pending || verdicts[index] == Verdict::Skipped) {
                selected = index;
                beginTest();
                return;
            }
        }
        Serial0.println("No pending tests. Use list to review results or run <1-8> to retest.");
    } else if (strncmp(command, "run ", 4) == 0 && strlen(command) == 5 &&
               command[4] >= '1' && command[4] < '1' + count) {
        selected = command[4] - '1';
        beginTest();
    } else {
        Serial0.println("Invalid command or state. Enter help.");
    }
}

void pollSerial() {
    static char line[48] = {};
    static size_t length = 0;
    static bool truncated = false;
    for (int budget = 64; budget > 0 && Serial0.available(); --budget) {
        const int byte = Serial0.read();
        if (byte == '\r' || byte == '\n') {
            if (length == 0 && !truncated) continue;
            Serial0.println();
            if (truncated) {
                Serial0.println("Command too long.");
            } else {
                while (length > 0 && line[length - 1] == ' ') --length;
                line[length] = '\0';
                const char *command = line;
                while (*command == ' ') ++command;
                if (*command) onCommand(command);
            }
            length = 0;
            truncated = false;
            showPromptIfReady();
        } else if (byte == '\b' || byte == 127) {
            if (length > 0 && !truncated) {
                --length;
                Serial0.print("\b \b");
            }
        } else if (byte >= ' ' && byte <= '~' && !truncated) {
            if (length + 1 < sizeof(line)) {
                line[length++] = static_cast<char>(byte);
                Serial0.write(static_cast<uint8_t>(byte));
            } else {
                truncated = true;
            }
        }
    }
}
#endif
}

void setup() {
    Serial0.begin(115200, SERIAL_8N1, 59, 58);
#if NM_FACTORY_USE_LCD
    Serial0.printf("\n[BASE FACTORY] NM-CYD-S31 / fixture %s\n", topboard::name);
    if (!board::beginBus()) {
        Serial0.println("[BASE FACTORY] Shared I2C setup failed");
        return;
    }
    displayReady = topboard::beginDisplay();
    if (!displayReady) Serial0.println("[BASE FACTORY] Display setup failed; touch diagnostics still available");
    const bool touchReady = topboard::beginTouch();
    if (!touchReady) Serial0.println("[BASE FACTORY] Fixture touch startup check failed");
    if (!displayReady) return;
    lcd.setTextWrap(false);
    pinMode(board::boot, INPUT_PULLUP);
    if (touchReady && !topboard::calibrateTouch(digitalRead(board::boot) == LOW)) {
        Serial0.println("[BASE FACTORY] Touch calibration incomplete; keeping the previous calibration");
    }
    Serial0.println("[FACTORY] DVP camera live preview enabled on LCD fixture");
    updateResultLed();
    draw();
    topboard::discardPendingTap();
    Serial0.println("[BASE FACTORY] Factory overview ready; startup color diagnostics disabled");
#else
    Serial0.println("\n[BASE FACTORY] NM-CYD-S31 / serial console");
    if (!board::beginBus()) {
        Serial0.println("[BASE FACTORY] Shared I2C setup failed");
    } else if (!board::configureOutputs(board::lcdBacklight, 0)) {
        Serial0.println("[BASE FACTORY] Could not hold the backlight off");
    } else {
        updateResultLed();
    }
    showHelp();
    showResults();
    showPromptIfReady();
#endif
}

void loop() {
#if NM_FACTORY_USE_LCD
    if (scopeProbeActive) {
        topboard::updateScopeProbe();
        delay(1);
        return;
    }
    for (unsigned budget = 16; budget && Serial0.available(); --budget) {
        if (Serial0.read() == 's' && displayReady && screen == Screen::Overview) {
            scopeProbeActive = topboard::beginScopeProbe();
            if (scopeProbeActive) return;
        }
    }
    const bool rgbRunning = screen == Screen::Test && stage == Stage::Active && test() == Test::Rgb;
    int16_t x, y;
    if (!rgbRunning && topboard::tap(x, y) && displayReady) onTap(x, y);
    if (displayReady && screen == Screen::Test) updateTest();
#else
    pollSerial();
    const Stage previousStage = stage;
    const bool wasRunningSuite = suiteRunning;
    updateTest();
    advanceSuite();
    if (previousStage != stage || wasRunningSuite != suiteRunning) showPromptIfReady();
#endif
    delay(1);
}
