#pragma once

#include <Arduino.h>
#include <atomic>
#include <esp_twai.h>
#include <freertos/queue.h>

namespace industry::fieldbus {
inline constexpr unsigned samples = 256;
inline constexpr unsigned payloadBits = 32;
inline constexpr uint16_t start = 0xffff;
inline constexpr uint16_t finish = 0xfffe;
inline constexpr uint16_t diagnostics = 0xfffd;
inline constexpr uint16_t upstreamMismatch = 0x8000;
inline constexpr uint32_t startRequest = 0x4e4d0101;
inline constexpr uint32_t startReply = 0x4e4d0102;
inline constexpr uint32_t reportRequest = 0x4e4d0103;

struct Frame {
    uint16_t session;
    uint16_t sequence;
    uint32_t value;
};

uint32_t pattern(uint16_t session, uint16_t sequence);
unsigned bitErrors(uint32_t actual, uint32_t expected);
uint32_t packCounters(uint32_t upper, uint32_t lower);

class Can {
public:
    struct Diagnostics {
        twai_node_status_t status;
        uint32_t rxFrames;
        uint32_t ackErrors;
        uint32_t lastErrorFlags;
    };

    esp_err_t begin(bool fixture);
    esp_err_t end();
    bool send(const Frame &message);
    bool receive(Frame &message);
    uint32_t errors() const;
    Diagnostics diagnostics() const;
    void recoverIfBusOff();

private:
    static bool ARDUINO_ISR_ATTR onRx(twai_node_handle_t, const twai_rx_done_event_data_t *, void *);
    static bool ARDUINO_ISR_ATTR onTx(twai_node_handle_t, const twai_tx_done_event_data_t *, void *);

    static bool ARDUINO_ISR_ATTR onError(twai_node_handle_t, const twai_error_event_data_t *, void *);

    twai_node_handle_t node_ = nullptr;
    QueueHandle_t queue_ = nullptr;
    uint32_t txId_ = 0;
    uint32_t rxId_ = 0;
    bool enabled_ = false;
    bool pending_ = false;
    bool recovering_ = false;
    uint32_t recoveryStarted_ = 0;
    uint8_t txBytes_[8]{};
    twai_frame_t tx_{};
    std::atomic<uint32_t> txAck_{0};
    std::atomic<uint32_t> lineErrors_{0};
    std::atomic<uint32_t> rxFrames_{0};
    std::atomic<uint32_t> ackErrors_{0};
    std::atomic<uint32_t> lastErrorFlags_{0};
};

class Rs485 {
public:
    static void setReceiveIdle();
    esp_err_t begin(bool fixture);
    uint32_t rxBytes() const { return rxBytes_; }
    uint32_t rxWhileSending() const { return rxWhileSending_; }
    uint32_t uartErrors() const { return uartErrors_.load(std::memory_order_relaxed); }
    void logRx() const;
    esp_err_t end();
    bool send(const Frame &message);
    bool receive(Frame &message);
    uint32_t errors() const { return errors_ + uartErrors(); }

private:
    static constexpr unsigned frameSize = 12;
    bool fixture_ = false;
    uint8_t bytes_[frameSize]{};
    unsigned used_ = 0;
    uint32_t lastByte_ = 0;
    uint32_t errors_ = 0;
    uint32_t rxBytes_ = 0;
    uint32_t rxWhileSending_ = 0;
    uint32_t validFrames_ = 0;
    uint32_t oppositeFrames_ = 0;
    uint8_t rxPrefix_[frameSize]{};
    std::atomic<uint32_t> uartErrors_{0};
};
}
