#include "fieldbus.h"
#include "industry.h"
#include "pins.h"

#include <Arduino_GFX_Library.h>
#include <driver/gpio.h>

namespace industry {
extern Arduino_ST7789 &screen;
}

namespace {
using namespace industry::fieldbus;
using industry::screen;

constexpr uint16_t background = 0x0863;
constexpr uint16_t white = 0xffff;
constexpr uint16_t green = 0x07e0;
constexpr uint16_t amber = 0xfd20;
constexpr uint16_t red = 0xf986;

enum class Stage { Waiting, Starting, Receiving, Done, TimedOut };
constexpr int rowY[] = {43, 65, 87, 109, 131, 172, 194, 216, 238, 260, 293};
constexpr unsigned columns = 18;
constexpr unsigned rowCount = sizeof(rowY) / sizeof(rowY[0]);

struct DisplayRow {
    char text[columns + 1]{};
    uint16_t color = white;
};
DisplayRow desired[rowCount];
DisplayRow drawn[rowCount];
bool lcdReady;

void row(unsigned index, uint16_t color, const char *format, ...) {
    va_list args;
    va_start(args, format);
    vsnprintf(desired[index].text, sizeof(desired[index].text), format, args);
    va_end(args);
    desired[index].color = color;
}

void drawChangedRow() {
    // Paint at most one changed line between bus service calls.
    static unsigned next = 0;
    for (unsigned checked = 0; checked < rowCount; ++checked) {
        const unsigned i = next;
        next = (next + 1) % rowCount;
        if (desired[i].color == drawn[i].color && strcmp(desired[i].text, drawn[i].text) == 0) continue;
        screen.setTextColor(desired[i].color, background);
        screen.setCursor(10, rowY[i]);
        char padded[columns + 1];
        snprintf(padded, sizeof(padded), "%-18s", desired[i].text);
        screen.print(padded);
        drawn[i] = desired[i];
        break;
    }
}

template <typename Bus>
class Responder {
public:
    Responder(Bus &bus, const char *name) : bus_(bus), name_(name) {}

    void service() {
        const uint32_t now = millis();
        if (session_ && now - lastActivity_ >= 3000) {
            if (!reported_) {
                stage_ = Stage::TimedOut;
                Serial0.printf("[%s] Session %04X expired | samples=%u/%u\r\n",
                               name_, static_cast<unsigned>(session_), compared_, samples);
            }
            session_ = 0;
        }
        Frame request{};
        if (!bus_.receive(request)) return;
        ++rxFrames_;
        if (!request.session) return;
        if (request.sequence == start && request.value == startRequest) {
            if (request.session != session_) {
                session_ = displayedSession_ = request.session;
                stage_ = Stage::Starting;
                compared_ = badBits_ = txFailures_ = 0;
                next_ = 0;
                baseline_ = bus_.errors();
                reported_ = false;
                Serial0.printf("[%s] START | session=%04X\r\n", name_, static_cast<unsigned>(session_));
            }
            lastActivity_ = now;
            if (!reported_) startReplySent_ = send(request, startReply);
        } else if (request.session == session_) {
            lastActivity_ = now;
            if (request.sequence < samples && !reported_) {
                stage_ = Stage::Receiving;
                const uint32_t expected = pattern(session_, request.sequence);
                const unsigned errors = bitErrors(request.value, expected);
                if (request.sequence >= next_) {
                    next_ = request.sequence + 1;
                    ++compared_;
                    badBits_ += errors;
                }
                if (errors) request.sequence |= upstreamMismatch;
                send(request, ~expected);
            } else if (request.sequence == finish && request.value == reportRequest) {
                send(request, packCounters(compared_, badBits_));
            } else if (request.sequence == diagnostics && request.value == reportRequest) {
                const uint32_t lineErrors = bus_.errors() - baseline_;
                send(request, packCounters(lineErrors, txFailures_));
                if (!reported_) {
                    Serial0.printf("[%s] DONE | session=%04X | samples=%u/%u | payload_bit_errors=%u/%u"
                                   " | line_errors=%lu | TX_failed=%u\r\n",
                                   name_, static_cast<unsigned>(session_), compared_, samples, badBits_,
                                   compared_ * payloadBits, static_cast<unsigned long>(lineErrors), txFailures_);
                    stage_ = Stage::Done;
                    reported_ = true;
                }
            }
        }
    }

    void render(unsigned first, esp_err_t status) const {
        if (status != ESP_OK) {
            row(first, red, "%s INIT FAIL", name_);
            row(first + 1, red, "%s", esp_err_to_name(status));
            return;
        }
        const auto lineErrors = bus_.errors();
        const char *message = "WAIT START";
        uint16_t color = green;
        switch (stage_) {
            case Stage::Starting:
                message = startReplySent_ ? "START ACK" : "START TX ERR";
                color = startReplySent_ ? green : red;
                break;
            case Stage::Receiving: message = "RUNNING"; break;
            case Stage::Done:
                message = "DONE";
                if (compared_ != samples || badBits_ || txFailures_ || lineErrors != baseline_) color = amber;
                break;
            case Stage::TimedOut: message = "TIMEOUT"; color = red; break;
            case Stage::Waiting: break;
        }
        row(first, color, "%s %s", name_, message);
        if (displayedSession_) {
            row(first + 1, white, "%04X %u/%u", static_cast<unsigned>(displayedSession_), compared_, samples);
            row(first + 2, white, "Bit errors %u", badBits_);
            row(first + 3, white, "Err %lu TX %u",
                static_cast<unsigned long>(lineErrors - baseline_), txFailures_);
        } else {
            row(first + 1, white, "Valid RX %lu", static_cast<unsigned long>(rxFrames_));
            row(first + 3, white, "Line errors %lu", static_cast<unsigned long>(lineErrors));
        }
    }

    uint32_t receivedFrames() const { return rxFrames_; }
    bool active() const { return session_ && !reported_; }

private:
    bool send(Frame request, uint32_t value) {
        request.value = value;
        if (bus_.send(request)) return true;
        ++txFailures_;
        return false;
    }

    Bus &bus_;
    const char *name_;
    uint16_t session_ = 0;
    uint16_t displayedSession_ = 0;
    uint16_t next_ = 0;
    uint32_t lastActivity_ = 0;
    uint32_t baseline_ = 0;
    unsigned compared_ = 0;
    unsigned badBits_ = 0;
    unsigned txFailures_ = 0;
    uint32_t rxFrames_ = 0;
    Stage stage_ = Stage::Waiting;
    bool startReplySent_ = false;
    bool reported_ = false;
};

Can canBus;
Rs485 rs485Bus;
Responder<Can> can(canBus, "CAN");
Responder<Rs485> rs485(rs485Bus, "RS485");
esp_err_t canStatus;
esp_err_t rs485Status;

void refreshDisplay() {
    can.render(0, canStatus);
    rs485.render(5, rs485Status);
    if (rs485Status == ESP_OK) {
        row(9, white, "RX %lu TXrx %lu", static_cast<unsigned long>(rs485Bus.rxBytes()),
            static_cast<unsigned long>(rs485Bus.rxWhileSending()));
    }
    if (canStatus == ESP_OK) {
        const auto info = canBus.diagnostics();
        if (info.status.state == TWAI_ERROR_BUS_OFF) row(4, red, "CAN BUS OFF");
        else row(4, white, "TEC %u REC %u", static_cast<unsigned>(info.status.tx_error_count),
                 static_cast<unsigned>(info.status.rx_error_count));
        row(10, white, "CAN ACK err %lu", static_cast<unsigned long>(info.ackErrors));
        if (can.receivedFrames() == 0) {
            row(1, white, "CAN RX %lu", static_cast<unsigned long>(info.rxFrames));
        }
    }
}
}

void setup() {
    Rs485::setReceiveIdle();
    gpio_set_level(static_cast<gpio_num_t>(industry::pins::relayControl), HIGH);
    pinMode(industry::pins::relayControl, OUTPUT_OPEN_DRAIN);
    Serial0.begin(115200, SERIAL_8N1, industry::pins::consoleRx, industry::pins::consoleTx);
    Serial0.println("[NM-CYD-S31 INDUSTRY FIELD BUS FIXTURE v1]");
    const auto lcd = industry::lcd();
    lcdReady = lcd.ok;
    Serial0.printf("[lcd] %s | %s\r\n", lcd.ok ? "INIT" : "FAIL", lcd.detail);
    if (lcdReady) {
        screen.fillScreen(background);
        screen.setTextSize(2);
        screen.setTextColor(white);
        screen.setCursor(10, 12);
        screen.print("Fieldbus fixture");
        screen.drawFastHLine(10, 34, 220, 0x5ad6);
        screen.drawFastHLine(10, 157, 220, 0x5ad6);
        screen.drawFastHLine(10, 283, 220, 0x5ad6);
    }
    canStatus = canBus.begin(true);
    rs485Status = rs485Bus.begin(true);
    Serial0.printf("[can] Classical CAN 500 kbit/s | %s\r\n", canStatus == ESP_OK ? "READY" : esp_err_to_name(canStatus));
    Serial0.printf("[rs485] SLAVE 9600 8N1 | %s\r\n", rs485Status == ESP_OK ? "READY" : esp_err_to_name(rs485Status));
}

void loop() {
    if (canStatus == ESP_OK) {
        can.service();
        static uint32_t lastRecoveryCheck = 0;
        const uint32_t now = millis();
        if (now - lastRecoveryCheck >= 100) {
            lastRecoveryCheck = now;
            canBus.recoverIfBusOff();
        }
    }
    if (rs485Status == ESP_OK) {
        rs485.service();
        static uint32_t lastLog = 0;
        static uint32_t lastBytes = 0, lastErrors = 0;
        const uint32_t bytes = rs485Bus.rxBytes(), errors = rs485Bus.errors();
        if (!rs485.active() && millis() - lastLog >= 1000 &&
            (bytes != lastBytes || errors != lastErrors)) {
            rs485Bus.logRx();
            lastLog = millis();
            lastBytes = bytes;
            lastErrors = errors;
        }
    }
    if (lcdReady) {
        static uint32_t lastDisplay = millis() - 100;
        const uint32_t now = millis();
        if (now - lastDisplay >= 100) {
            lastDisplay = now;
            refreshDisplay();
        }
        drawChangedRow();
    }
    delay(1);
}
