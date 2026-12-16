#include "fieldbus.h"
#include "industry.h"

#include <esp_random.h>

namespace industry {
namespace {
using namespace fieldbus;

template <typename Bus>
bool receiveReply(Bus &bus, const Frame &request, Frame &reply, uint32_t timeoutMs) {
    const uint32_t began = millis();
    do {
        if (bus.receive(reply) && reply.session == request.session &&
            (reply.sequence == request.sequence ||
             (request.sequence < samples && reply.sequence == (request.sequence | upstreamMismatch)))) {
            return true;
        }
        delay(1);
    } while (millis() - began < timeoutMs);
    return false;
}

void logStartFailure(const Can &bus, unsigned acknowledged, unsigned attempts) {
    const auto info = bus.diagnostics();
    Serial0.printf("[can] START failed | CAN ACK=%u/%u RX frames=%lu line_errors=%lu ACK_errors=%lu\r\n",
                   acknowledged, attempts, static_cast<unsigned long>(info.rxFrames),
                   static_cast<unsigned long>(bus.errors()), static_cast<unsigned long>(info.ackErrors));
    Serial0.printf("[can] TWAI | TEC=%u REC=%u state=%u last_error=0x%lX\r\n",
                   static_cast<unsigned>(info.status.tx_error_count),
                   static_cast<unsigned>(info.status.rx_error_count), static_cast<unsigned>(info.status.state),
                   static_cast<unsigned long>(info.lastErrorFlags));
}

void logStartFailure(const Rs485 &bus, unsigned written, unsigned attempts) {
    Serial0.printf("[rs485] MASTER START failed | UART writes=%u/%u\r\n", written, attempts);
    bus.logRx();
}

template <typename Bus>
checks::Outcome testBus(Bus &bus, const char *name, const char *link) {
    const esp_err_t began = bus.begin(false);
    if (began != ESP_OK) {
        checks::Outcome result{false, {}};
        snprintf(result.detail, sizeof(result.detail), "Bus setup: %s", esp_err_to_name(began));
        return result;
    }
    const auto test = [&]() -> checks::Outcome {
        const uint16_t session = 1 + esp_random() % UINT16_MAX;
        Serial0.printf("[%s] Fixture v1 | %s | %u samples | session=%04X\r\n", name, link,
                       samples, static_cast<unsigned>(session));
        progress("Starting bus fixture");
        Frame reply{};
        const Frame request{session, start, startRequest};
        bool ready = false;
        unsigned sent = 0, attempts = 0;
        while (attempts < 3 && !ready) {
            ++attempts;
            if (bus.send(request)) ++sent;
            ready = receiveReply(bus, request, reply, 250) && reply.value == startReply;
        }
        if (!ready) {
            logStartFailure(bus, sent, attempts);
            return {false, "No fixture START reply\nCheck wiring and peer"};
        }

        progress("Exchanging data\n256 sample frames");
        unsigned success = 0, received = 0, timeouts = 0, wrong = 0, badBits = 0, txFailed = 0;
        for (uint16_t seq = 0; seq < samples; ++seq) {
            const Frame data{session, seq, pattern(session, seq)};
            if (!bus.send(data)) ++txFailed;
            if (!receiveReply(bus, data, reply, 80)) {
                ++timeouts;
                continue;
            }
            ++received;
            const unsigned wrongBits = bitErrors(reply.value, ~data.value);
            badBits += wrongBits;
            if (wrongBits || (reply.sequence & upstreamMismatch)) ++wrong;
            else ++success;
        }

        const Frame finishRequest{session, finish, reportRequest};
        const Frame diagnosticRequest{session, diagnostics, reportRequest};
        Frame upstream{}, peerDiagnostics{};
        const bool haveUpstream = bus.send(finishRequest) && receiveReply(bus, finishRequest, upstream, 250);
        const bool haveDiagnostics = bus.send(diagnosticRequest) &&
            receiveReply(bus, diagnosticRequest, peerDiagnostics, 250);
        const unsigned upSamples = upstream.value >> 16;
        const unsigned upBits = upSamples * payloadBits;
        const unsigned upErrors = upstream.value & UINT16_MAX;
        const bool validUpstream = haveUpstream && upSamples <= samples && upSamples >= received && upErrors <= upBits;
        const unsigned downBits = received * payloadBits;
        const unsigned fixtureErrors = peerDiagnostics.value >> 16;
        const unsigned fixtureTxFailed = peerDiagnostics.value & UINT16_MAX;
        const uint32_t localErrors = bus.errors();
        const double successRate = 100.0 * success / samples;

        Serial0.printf("[%s] Exchanges %u/%u (%.2f%%) | timeout=%u wrong=%u DUT_tx_failed=%u\r\n",
                       name, success, samples, successRate, timeouts, wrong, txFailed);
        if (validUpstream && upBits) {
            Serial0.printf("[%s] DUT -> fixture | samples=%u | payload_bit_errors=%u/%u (%.4f%%)\r\n",
                           name, upSamples, upErrors, upBits, 100.0 * upErrors / upBits);
        } else {
            Serial0.printf("[%s] DUT -> fixture | payload BER unavailable\r\n", name);
        }
        if (downBits) {
            Serial0.printf("[%s] Fixture -> DUT | samples=%u | payload_bit_errors=%u/%u (%.4f%%)\r\n",
                           name, received, badBits, downBits, 100.0 * badBits / downBits);
        } else {
            Serial0.printf("[%s] Fixture -> DUT | payload BER unavailable\r\n", name);
        }
        Serial0.printf("[%s] DUT line errors=%lu\r\n", name, static_cast<unsigned long>(localErrors));
        if (haveDiagnostics) {
            Serial0.printf("[%s] Fixture line errors=%u | fixture_tx_failed=%u\r\n",
                           name, fixtureErrors, fixtureTxFailed);
        } else {
            Serial0.printf("[%s] Fixture diagnostics unavailable\r\n", name);
        }

        checks::Outcome result{success == samples && !txFailed && validUpstream && upSamples == samples &&
                                   !upErrors && haveDiagnostics && !fixtureErrors && !fixtureTxFailed && !localErrors, {}};
        char up[24] = "Up BER n/a";
        char down[24] = "Down BER n/a";
        char peer[24] = "Peer stats n/a";
        if (validUpstream && upBits) snprintf(up, sizeof(up), "Up %u/%u bits", upErrors, upBits);
        if (downBits) snprintf(down, sizeof(down), "Down %u/%u bits", badBits, downBits);
        if (haveDiagnostics) snprintf(peer, sizeof(peer), "Peer err %u TX %u", fixtureErrors, fixtureTxFailed);
        snprintf(result.detail, sizeof(result.detail),
                 "OK %u/%u %.1f%%\nTimeout %u Bad %u\nDUT err %lu TX %u\n%s\n%s\n%s",
                 success, samples, successRate, timeouts, wrong, static_cast<unsigned long>(localErrors),
                 txFailed, up, down, peer);
        return result;
    };
    auto result = test();
    const auto ended = bus.end();
    if (ended != ESP_OK) {
        Serial0.printf("[%s] Bus cleanup failed | %s\r\n", name, esp_err_to_name(ended));
        result.ok = false;
        const size_t length = strlen(result.detail);
        snprintf(result.detail + length, sizeof(result.detail) - length, "\nBus cleanup failed");
    }
    return result;
}
}

checks::Outcome can() {
    static fieldbus::Can bus;
    return testBus(bus, "can", "Classical CAN 500 kbit/s");
}

checks::Outcome rs485() {
    fieldbus::Rs485 bus;
    return testBus(bus, "rs485", "9600 8N1");
}
}
