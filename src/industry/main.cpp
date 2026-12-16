#include "industry.h"
#include "fieldbus.h"
#include "pins.h"

#include <Arduino_GFX_Library.h>
#include <driver/gpio.h>

namespace industry {
extern Arduino_ST7789 &screen;
}

namespace {
using industry::screen;
using industry::tap;

checks::Outcome relay();

enum class Verdict { Pending, Pass, Fail, Skip };
struct Test {
    const char *name;
    checks::Outcome (*run)();
    Verdict result = Verdict::Pending;
};

Test tests[] = {
    {"eth", industry::ethernet},
    {"lcd", nullptr},
    {"touch", nullptr},
    {"usb", industry::usb},
    {"can", industry::can},
    {"rs485", industry::rs485},
    {"relay", relay},
};
bool fieldbusReady = false;
constexpr int lcdIndex = 1;
constexpr int touchIndex = 2;
constexpr int count = sizeof(tests) / sizeof(tests[0]);
constexpr int rowTop = 42;
constexpr int rowHeight = 30;
constexpr uint32_t panelTimeoutMs = 10000;
constexpr uint16_t background = 0x0863;
constexpr uint16_t tile = 0x2128;
constexpr uint16_t accent = 0x047a;
constexpr uint16_t white = 0xffff;
enum class Page { Check, Stopped, Bars, Menu, Ready, Result };
Page page = Page::Stopped;
bool displayReady = false;
bool panelPassed = false;
int selected = 0;
uint32_t panelStarted = 0;
uint32_t panelEdges = 0;
unsigned secondsShown = 0;
checks::Outcome lastOutcome{};

const char *const titles[] = {"Gigabit Ethernet", "LCD", "FT6336 touch", "USB Host", "CAN", "RS485", "GPIO3 relay"};
const char *const instructions[] = {
    "Connect to the Gigabit switch. Start the PC fixture service on the same subnet.",
    "", "", "Insert a High-Speed FAT32 USB drive.", "Connect the CAN fixture at 500 kbit/s.",
    "Connect the RS485 fixture at 9600 8N1.", "Disconnect loads. Measure U11 COM-NO continuity.",
};
static_assert(sizeof(titles) / sizeof(titles[0]) == count && sizeof(instructions) / sizeof(instructions[0]) == count);

void label(int x, int y, const char *value, uint16_t color = white) {
    screen.setCursor(x, y);
    screen.setTextColor(color);
    screen.setTextSize(2);
    screen.print(value);
}

void header(const char *title) {
    screen.fillScreen(background);
    label(10, 12, title);
}

void paragraph(int y, const char *value) {
    constexpr size_t columns = 18;
    while (*value && y < 250) {
        size_t length = 0;
        while (length < columns && value[length] && value[length] != '\n') ++length;
        if (length == columns && value[length] && value[length] != ' ' && value[length] != '\n') {
            size_t split = length;
            while (split && value[split] != ' ') --split;
            if (split) length = split;
        }
        char line[columns + 1]{};
        memcpy(line, value, length);
        label(10, y, line);
        value += length;
        while (*value == ' ') ++value;
        if (*value == '\n') ++value;
        y += 21;
    }
}

void button(bool right, const char *value) {
    const int x = right ? 124 : 10;
    screen.fillRoundRect(x, 271, 106, 39, 5, right ? accent : tile);
    label(x + (106 - 12 * static_cast<int>(strlen(value))) / 2, 283, value);
}

int buttonHit(int x, int y) {
    if (y < 271 || y >= 310) return 0;
    if (x >= 10 && x < 116) return -1;
    return x >= 124 && x < 230 ? 1 : 0;
}

const char *tag(Verdict result) {
    switch (result) {
        case Verdict::Pass: return "PASS";
        case Verdict::Fail: return "FAIL";
        case Verdict::Skip: return "SKIP";
        case Verdict::Pending: return "PENDING";
    }
    return "PENDING";
}

void list() {
    unsigned passed = 0;
    for (const auto &test : tests) {
        Serial0.printf("%-6s %s\r\n", test.name, tag(test.result));
        passed += test.result == Verdict::Pass;
    }
    Serial0.printf("%u/%u passed%s\r\n", passed, count, passed == count ? " | BOARD PASS" : "");
}

void menu() {
    page = Page::Menu;
    header("Industry factory");
    for (int i = 0; i < count; ++i) {
        const int y = rowTop + rowHeight * i;
        screen.fillRoundRect(10, y, 220, 27, 4, tile);
        label(16, y + 6, tests[i].name);
        const Verdict result = tests[i].result;
        label(172, y + 6, tag(result), result == Verdict::Pass ? 0x07e8 : result == Verdict::Fail ? 0xf986 : white);
    }
    button(false, "New");
    button(true, "Run all");
}

void stopPanel(const char *reason) {
    panelPassed = false;
    page = Page::Stopped;
    tests[lcdIndex].result = tests[touchIndex].result = Verdict::Fail;
    Serial0.printf("[lcd] FAIL | %s\r\n[touch] FAIL | %s\r\n", reason, reason);
    if (!displayReady) return;
    header("Test stopped");
    label(10, 52, "LCD / Touch FAIL", 0xf986);
    paragraph(86, reason);
    button(true, "Retest");
}

void checkPanel() {
    panelPassed = false;
    const auto lcd = industry::lcd();
    displayReady = lcd.ok;
    if (!displayReady) {
        stopPanel(lcd.detail);
        return;
    }
    Serial0.printf("[lcd] %s; waiting for visual confirmation\r\n", lcd.detail);
    delay(1000);
    header("LCD + FT6336");
    constexpr uint16_t colors[] = {0xf800, 0x07e0, 0x001f, 0xffff, 0x0000};
    for (int i = 0; i < 5; ++i) screen.fillRect(10, 44 + i * 28, 220, 28, colors[i]);
    screen.drawRect(10, 44, 220, 140, white);
    paragraph(199, "Check five bars. Tap OK if correct.");
    button(true, "OK");
    const auto touch = industry::beginTouch();
    if (!touch.ok) {
        stopPanel(touch.detail);
        return;
    }
    Serial0.printf("[touch] %s; waiting for a tap and GPIO38 IRQ\r\n", touch.detail);
    page = Page::Check;
    tests[lcdIndex].result = tests[touchIndex].result = Verdict::Pending;
    panelEdges = industry::touchInterruptCount();
    panelStarted = millis();
    secondsShown = 0;
    Serial0.println("LCD/FT6336: tap OK within 10 s.");
}

bool confirm(const char *prompt, const char *yes = "Pass", const char *no = "Fail",
             bool uartVerdict = false, const char *status = nullptr) {
    header(titles[selected]);
    if (status) label(10, 48, status);
    paragraph(status ? 78 : 54, prompt);
    button(false, no);
    button(true, yes);
    Serial0.println(prompt);
    if (uartVerdict) Serial0.println("Tap Pass/Fail or enter p/f (30 s).");
    const uint32_t started = millis();
    while (millis() - started < 30000) {
        int x, y;
        if (tap(x, y)) {
            const int hit = buttonHit(x, y);
            if (hit) return hit > 0;
        }
        if (uartVerdict) {
            const int c = Serial0.read();
            if (c == 'p' || c == 'f') return c == 'p';
        }
        delay(1);
    }
    return false;
}

checks::Outcome relay() {
    Serial0.println("Measure U11 COM-NO. Relay starts released, closes for 5 s, then opens.");
    for (bool energized : {false, true, false}) {
        digitalWrite(industry::pins::relayControl, energized ? LOW : HIGH);
        Serial0.println(energized ? "[relay] Energized" : "[relay] Released");
        industry::progress(energized ? "COM-NO should close for 5 s." : "COM-NO should be open.");
        const uint32_t started = millis();
        const uint32_t duration = energized ? 5000 : 2000;
        while (millis() - started < duration) {
            delay(1);
        }
    }
    industry::discardTouch();
    return confirm("Did COM-NO open, close, then open again?", "Pass", "Fail", true)
               ? checks::Outcome{true, "Relay contact sequence confirmed"}
               : checks::Outcome{false, "Relay contact sequence not confirmed"};
}

void printOutcome(const char *name, const char *verdict, const checks::Outcome &outcome) {
    Serial0.printf("[%s] %s\r\n", name, verdict);
    for (const char *line = outcome.detail; *line;) {
        const size_t length = strcspn(line, "\r\n");
        if (length) Serial0.printf("[%s]   %.*s\r\n", name, static_cast<int>(length), line);
        line += length;
        line += strspn(line, "\r\n");
    }
}

bool confirmFieldbus() {
    if (!fieldbusReady) {
        fieldbusReady = confirm("Verify CAN and RS485 RX paths are 3.3 V-safe.", "Ready", "Skip");
    }
    return fieldbusReady;
}

void run(Test &test) {
    selected = static_cast<int>(&test - tests);
    if ((test.run == industry::can || test.run == industry::rs485) && !confirmFieldbus()) {
        test.result = Verdict::Skip;
        lastOutcome = {false, "Check both RX paths before testing."};
        printOutcome(test.name, "SKIP", lastOutcome);
        return;
    }
    Serial0.printf("[%s] RUNNING\r\n", test.name);
    industry::progress(instructions[selected]);
    lastOutcome = test.run();
    industry::discardTouch();
    test.result = lastOutcome.ok ? Verdict::Pass : Verdict::Fail;
    printOutcome(test.name, tag(test.result), lastOutcome);
}

void result() {
    page = Page::Result;
    header(titles[selected]);
    label(10, 52, tag(tests[selected].result), lastOutcome.ok ? 0x07e8 : 0xf986);
    paragraph(88, lastOutcome.detail);
    button(false, "Menu");
    button(true, "Retest");
}

void newBoard() {
    for (auto &test : tests) test.result = Verdict::Pending;
    fieldbusReady = false;
    checkPanel();
}

void runAll(bool fromScreen) {
    for (int i = 0; i < count; ++i) {
        if (!tests[i].run) continue;
        selected = i;
        if (!fromScreen || confirm(instructions[i], "Start", "Skip")) {
            run(tests[i]);
            if (fromScreen && !confirm(lastOutcome.detail, "Next", "Stop", false, tag(tests[i].result))) break;
        } else {
            tests[i].result = Verdict::Skip;
        }
    }
    list();
    menu();
}

void onTap(int x, int y) {
    const int hit = buttonHit(x, y);
    switch (page) {
        case Page::Check:
            if (hit > 0) {
                if (industry::touchInterruptCount() == panelEdges) {
                    stopPanel("No FT6336 GPIO38 interrupt.");
                    return;
                }
                panelPassed = true;
                tests[lcdIndex].result = tests[touchIndex].result = Verdict::Pass;
                Serial0.printf("[lcd] PASS | Display confirmed\r\n[touch] PASS | FT6336 tap x=%d y=%d, GPIO38 IRQ verified\r\n", x, y);
                menu();
            }
            break;
        case Page::Stopped:
            if (hit > 0) checkPanel();
            break;
        case Page::Bars:
            break;
        case Page::Menu:
            if (hit < 0) newBoard();
            else if (hit > 0) runAll(true);
            else if (x >= 10 && x < 230 && y >= rowTop && y < rowTop + count * rowHeight) {
                selected = (y - rowTop) / rowHeight;
                if (!tests[selected].run) {
                    checkPanel();
                    return;
                }
                page = Page::Ready;
                header(titles[selected]);
                paragraph(54, instructions[selected]);
                button(false, "Menu");
                button(true, "Start");
            }
            break;
        case Page::Ready:
        case Page::Result:
            if (hit < 0) menu();
            else if (hit > 0) {
                run(tests[selected]);
                result();
            }
            break;
    }
}

void help() {
    Serial0.println("help | list | new | run all | run eth | run lcd | run touch | run usb | run can | run rs485 | run relay");
    Serial0.println("run eth 10 | run eth 100 | run eth 1000  PHY speed diagnostics (Mb/s)");
    Serial0.println("lcd bars  Hold the direct-SPI color pattern; run lcd to resume the panel check");
    Serial0.println("run can echo | run rs485 echo  Single exchange with the PC adapter");
    Serial0.println("fieldbus ready  Acknowledge 3.3 V-safe RX paths on GPIO44 and GPIO42 for this board");
}

void command(const char *line) {
    if (strcmp(line, "help") == 0) help();
    else if (strcmp(line, "list") == 0) list();
    else if (strcmp(line, "new") == 0) {
        newBoard();
    } else if (strcmp(line, "run lcd") == 0 || strcmp(line, "run touch") == 0) {
        checkPanel();
    } else if (strcmp(line, "lcd bars") == 0) {
        panelPassed = false;
        page = Page::Bars;
        const auto lcd = industry::lcd();
        displayReady = lcd.ok;
        if (lcd.ok) Serial0.printf("[lcd] %s; enter run lcd to resume\r\n", lcd.detail);
        else stopPanel(lcd.detail);
    } else if (strcmp(line, "run eth 10") == 0 || strcmp(line, "run eth 100") == 0 ||
               strcmp(line, "run eth 1000") == 0) {
        unsigned speed = static_cast<unsigned>(atoi(line + 8));
        for (int i = 0; i < count; ++i) {
            if (tests[i].run == industry::ethernet) {
                selected = i;
                break;
            }
        }
        Serial0.printf("[eth] DIAGNOSTIC %u Mb/s RUNNING\r\n", speed);
        const auto outcome = industry::ethernetAtSpeed(speed);
        industry::discardTouch();
        char verdict[40];
        snprintf(verdict, sizeof(verdict), "DIAGNOSTIC %u Mb/s %s", speed, outcome.ok ? "PASS" : "FAIL");
        printOutcome("eth", verdict, outcome);
        if (panelPassed) menu();
    } else if (!panelPassed) {
        if (strcmp(line, "run usb") == 0) {
            Serial0.println("USB diagnostic via UART; panel check is still required for the suite.");
            for (auto &test : tests) {
                if (test.run == industry::usb) {
                    run(test);
                    break;
                }
            }
            return;
        }
        Serial0.println("Panel check required. Tap Retest or enter run lcd.");
    } else if (strcmp(line, "fieldbus ready") == 0) {
        fieldbusReady = true;
        Serial0.println("CAN and RS485 tests enabled for this board.");
    } else if (strcmp(line, "run can echo") == 0 || strcmp(line, "run rs485 echo") == 0) {
        const bool can = strcmp(line, "run can echo") == 0;
        const char *name = can ? "can" : "rs485";
        if (confirmFieldbus()) {
            const auto outcome = can ? industry::canEcho() : industry::rs485Echo();
            printOutcome(name, outcome.ok ? "ECHO PASS" : "ECHO FAIL", outcome);
        } else {
            Serial0.printf("[%s] ECHO SKIP\r\n", name);
        }
        menu();
    } else if (strcmp(line, "run all") == 0) {
        runAll(false);
    } else {
        for (auto &test : tests) {
            if (strncmp(line, "run ", 4) == 0 && strcmp(line + 4, test.name) == 0) {
                run(test);
                result();
                return;
            }
        }
        Serial0.println("Unknown command. Enter help.");
    }
}
}

void industry::progress(const char *message) {
    if (!displayReady || !panelPassed) return;
    header(titles[selected]);
    paragraph(54, message);
}

void setup() {
    industry::fieldbus::Rs485::setReceiveIdle();
    // Preload the released level before enabling the active-low optocoupler output.
    gpio_set_level(static_cast<gpio_num_t>(industry::pins::relayControl), HIGH);
    pinMode(industry::pins::relayControl, OUTPUT_OPEN_DRAIN);
    Serial0.begin(115200, SERIAL_8N1, industry::pins::consoleRx, industry::pins::consoleTx);
    Serial0.println("\n[NM-CYD-S31 INDUSTRY v0.1] UART0");
    help();
    checkPanel();
    Serial0.print("industry> ");
}

void loop() {
    static char line[48];
    static size_t length = 0;
    static bool overflow = false;
    if (page == Page::Check) {
        const uint32_t elapsed = millis() - panelStarted;
        if (elapsed >= panelTimeoutMs) {
            stopPanel("No screen confirmation in 10 s.");
        } else {
            const unsigned seconds = (panelTimeoutMs - elapsed + 999) / 1000;
            if (seconds != secondsShown) {
                secondsShown = seconds;
                char remaining[12];
                snprintf(remaining, sizeof(remaining), "%u s", seconds);
                screen.fillRect(10, 282, 85, 18, background);
                label(10, 283, remaining);
            }
        }
    }
    int x, y;
    if (displayReady && tap(x, y)) onTap(x, y);
    while (Serial0.available()) {
        const int c = Serial0.read();
        if (c == '\r' || c == '\n') {
            if (!length && !overflow) continue;
            Serial0.println();
            line[length] = '\0';
            if (overflow) Serial0.println("Command too long.");
            else command(line);
            length = 0;
            overflow = false;
            Serial0.print("industry> ");
        } else if ((c == '\b' || c == 127) && length && !overflow) {
            --length;
            Serial0.print("\b \b");
        } else if (c >= ' ' && c <= '~' && !overflow) {
            if (length + 1 == sizeof(line)) overflow = true;
            else {
                line[length++] = static_cast<char>(c);
                Serial0.write(static_cast<uint8_t>(c));
            }
        }
    }
    delay(1);
}
