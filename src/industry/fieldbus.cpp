#include "fieldbus.h"
#include "pins.h"

#include <driver/gpio.h>
#include <esp_twai_onchip.h>

namespace industry::fieldbus {
namespace {
constexpr uint32_t requestId = 0x533;
constexpr uint32_t replyId = 0x534;
constexpr uint8_t sync = 0xc3;
constexpr uint8_t requestDirection = 0x5a;
constexpr uint8_t replyDirection = 0xa5;

void encode(const Frame &message, uint8_t *bytes) {
    bytes[0] = message.session >> 8;
    bytes[1] = message.session;
    bytes[2] = message.sequence >> 8;
    bytes[3] = message.sequence;
    bytes[4] = message.value >> 24;
    bytes[5] = message.value >> 16;
    bytes[6] = message.value >> 8;
    bytes[7] = message.value;
}

Frame decode(const uint8_t *bytes) {
    return {uint16_t((bytes[0] << 8) | bytes[1]), uint16_t((bytes[2] << 8) | bytes[3]),
            (uint32_t(bytes[4]) << 24) | (uint32_t(bytes[5]) << 16) |
            (uint32_t(bytes[6]) << 8) | bytes[7]};
}

uint16_t crc16(const uint8_t *bytes, unsigned size) {
    uint16_t crc = 0xffff;
    for (unsigned i = 0; i < size; ++i) {
        crc ^= uint16_t(bytes[i]) << 8;
        for (unsigned bit = 0; bit < 8; ++bit) {
            crc = (crc << 1) ^ (crc & 0x8000 ? 0x1021 : 0);
        }
    }
    return crc;
}
}

uint32_t pattern(uint16_t session, uint16_t sequence) {
    switch (sequence & 7) {
        case 0: return 0;
        case 1: return UINT32_MAX;
        case 2: return 0x55555555;
        case 3: return 0xaaaaaaaa;
        default: {
            uint32_t value = (uint32_t(session) << 16) | sequence;
            value ^= value << 13;
            value ^= value >> 17;
            return value ^ (value << 5);
        }
    }
}

unsigned bitErrors(uint32_t actual, uint32_t expected) {
    return __builtin_popcount(actual ^ expected);
}

uint32_t packCounters(uint32_t upper, uint32_t lower) {
    return (min(upper, uint32_t(UINT16_MAX)) << 16) | min(lower, uint32_t(UINT16_MAX));
}

static_assert(std::atomic<uint32_t>::is_always_lock_free);

bool ARDUINO_ISR_ATTR Can::onRx(twai_node_handle_t node, const twai_rx_done_event_data_t *, void *data) {
    auto &bus = *static_cast<Can *>(data);
    uint8_t bytes[8]{};
    twai_frame_t frame{};
    frame.buffer = bytes;
    frame.buffer_len = sizeof(bytes);
    if (twai_node_receive_from_isr(node, &frame) != ESP_OK) return false;
    bus.rxFrames_.fetch_add(1, std::memory_order_relaxed);
    if (frame.header.id != bus.rxId_ ||
        frame.header.ide || frame.header.rtr || frame.header.fdf || frame.header.dlc != sizeof(bytes)) {
        return false;
    }
    BaseType_t wake = pdFALSE;
    if (xQueueSendFromISR(bus.queue_, bytes, &wake) != pdPASS) {
        bus.lineErrors_.fetch_add(1, std::memory_order_relaxed);
    }
    return wake == pdTRUE;
}

bool ARDUINO_ISR_ATTR Can::onTx(twai_node_handle_t, const twai_tx_done_event_data_t *event, void *data) {
    auto &bus = *static_cast<Can *>(data);
    bus.txAck_.store(event->is_tx_success ? 1 : 2, std::memory_order_release);
    return false;
}

bool ARDUINO_ISR_ATTR Can::onError(twai_node_handle_t, const twai_error_event_data_t *event, void *data) {
    auto &bus = *static_cast<Can *>(data);
    bus.lineErrors_.fetch_add(1, std::memory_order_relaxed);
    if (event->err_flags.ack_err) bus.ackErrors_.fetch_add(1, std::memory_order_relaxed);
    bus.lastErrorFlags_.store(event->err_flags.val, std::memory_order_relaxed);
    return false;
}

esp_err_t Can::begin(bool fixture) {
    if (node_) {
        const auto status = end();
        if (status != ESP_OK) return status;
    }
    queue_ = xQueueCreate(8, sizeof(txBytes_));
    if (!queue_) return ESP_ERR_NO_MEM;
    txId_ = fixture ? replyId : requestId;
    rxId_ = fixture ? requestId : replyId;
    lineErrors_.store(0, std::memory_order_relaxed);
    rxFrames_.store(0, std::memory_order_relaxed);
    ackErrors_.store(0, std::memory_order_relaxed);
    lastErrorFlags_.store(0, std::memory_order_relaxed);
    recovering_ = false;

    twai_onchip_node_config_t config{};
    config.io_cfg.tx = static_cast<gpio_num_t>(pins::canTx);
    config.io_cfg.rx = static_cast<gpio_num_t>(pins::canRx);
    config.io_cfg.quanta_clk_out = GPIO_NUM_NC;
    config.io_cfg.bus_off_indicator = GPIO_NUM_NC;
    config.bit_timing.bitrate = 500000;
    config.fail_retry_cnt = 0;
    config.tx_queue_depth = 1;
    config.flags.no_receive_rtr = true;
    esp_err_t status = twai_new_node_onchip(&config, &node_);
    if (status == ESP_OK) {
        twai_event_callbacks_t callbacks{};
        callbacks.on_rx_done = onRx;
        callbacks.on_tx_done = onTx;
        callbacks.on_error = onError;
        status = twai_node_register_event_callbacks(node_, &callbacks, this);
        if (status == ESP_OK) status = twai_node_enable(node_);
        enabled_ = status == ESP_OK;
    }
    if (status != ESP_OK) end();
    return status;
}

esp_err_t Can::end() {
    if (enabled_) {
        twai_node_status_t state{};
        twai_node_get_info(node_, &state, nullptr);
        if (state.state == TWAI_ERROR_BUS_OFF) {
            recoverIfBusOff();
            const uint32_t began = millis();
            do {
                delay(1);
                twai_node_get_info(node_, &state, nullptr);
            } while (state.state == TWAI_ERROR_BUS_OFF && millis() - began < 30);
            if (state.state == TWAI_ERROR_BUS_OFF) return ESP_ERR_TIMEOUT;
        }
        const auto status = twai_node_disable(node_);
        if (status != ESP_OK) return status;
        enabled_ = false;
    }
    if (node_) {
        const auto status = twai_node_delete(node_);
        if (status != ESP_OK) return status;
        node_ = nullptr;
    }
    if (queue_) {
        vQueueDelete(queue_);
        queue_ = nullptr;
    }
    pending_ = false;
    return ESP_OK;
}

bool Can::send(const Frame &message) {
    // The driver retains tx_ and its buffer until completion.
    if (pending_ && twai_node_transmit_wait_all_done(node_, 0) != ESP_OK) return false;
    pending_ = false;
    encode(message, txBytes_);
    tx_.header.id = txId_;
    tx_.header.dlc = sizeof(txBytes_);
    tx_.buffer = txBytes_;
    tx_.buffer_len = sizeof(txBytes_);
    txAck_.store(0, std::memory_order_relaxed);
    if (twai_node_transmit(node_, &tx_, 5) != ESP_OK) return false;
    pending_ = true;
    if (twai_node_transmit_wait_all_done(node_, 10) != ESP_OK) return false;
    pending_ = false;
    return txAck_.load(std::memory_order_acquire) == 1;
}

bool Can::receive(Frame &message) {
    uint8_t bytes[8];
    if (xQueueReceive(queue_, bytes, 0) != pdTRUE) return false;
    message = decode(bytes);
    return true;
}

uint32_t Can::errors() const {
    return lineErrors_.load(std::memory_order_relaxed);
}

Can::Diagnostics Can::diagnostics() const {
    Diagnostics snapshot{};
    if (enabled_) twai_node_get_info(node_, &snapshot.status, nullptr);
    snapshot.rxFrames = rxFrames_.load(std::memory_order_relaxed);
    snapshot.ackErrors = ackErrors_.load(std::memory_order_relaxed);
    snapshot.lastErrorFlags = lastErrorFlags_.load(std::memory_order_relaxed);
    return snapshot;
}

void Can::recoverIfBusOff() {
    twai_node_status_t status{};
    if (twai_node_get_info(node_, &status, nullptr) != ESP_OK) return;
    if (status.state != TWAI_ERROR_BUS_OFF) {
        recovering_ = false;
    } else if (!recovering_ || millis() - recoveryStarted_ >= 1000) {
        recovering_ = true;
        recoveryStarted_ = millis();
        twai_node_recover(node_);
    }
}

void Rs485::setReceiveIdle() {
    // TX high turns Q3 on, so RS_DIR is low (DE off, /RE active).
    gpio_set_level(static_cast<gpio_num_t>(pins::rs485Tx), HIGH);
    pinMode(pins::rs485Tx, OUTPUT);
}

esp_err_t Rs485::begin(bool fixture) {
    fixture_ = fixture;
    used_ = 0;
    errors_ = rxBytes_ = rxWhileSending_ = validFrames_ = oppositeFrames_ = 0;
    uartErrors_.store(0, std::memory_order_relaxed);
    Serial1.begin(9600, SERIAL_8N1, pins::rs485Rx, pins::rs485Tx);
    if (!Serial1) {
        setReceiveIdle();
        return ESP_FAIL;
    }
    // RO is high impedance when Q3 disables the receiver during transmission.
    gpio_pullup_en(static_cast<gpio_num_t>(pins::rs485Rx));
    Serial1.setRxTimeout(2);
    Serial1.onReceiveError([this](hardwareSerial_error_t) {
        uartErrors_.fetch_add(1, std::memory_order_relaxed);
    });
    return ESP_OK;
}

esp_err_t Rs485::end() {
    Serial1.end();
    setReceiveIdle();
    return ESP_OK;
}

bool Rs485::send(const Frame &message) {
    uint8_t bytes[frameSize] = {sync, fixture_ ? replyDirection : requestDirection};
    encode(message, bytes + 2);
    const uint16_t crc = crc16(bytes + 1, frameSize - 3);
    bytes[frameSize - 2] = crc >> 8;
    bytes[frameSize - 1] = crc;
    // Q3 handles DE/RE at bit level. Leave an idle gap between each
    // received frame and the next transmission in either direction.
    if (rxBytes_) {
        const uint32_t elapsed = millis() - lastByte_;
        if (elapsed < 5) delay(5 - elapsed);
    }
    const int queuedBefore = Serial1.available();
    const bool written = Serial1.write(bytes, sizeof(bytes)) == sizeof(bytes);
    Serial1.flush(true);
    // The peer waits at least one frame gap before replying. Bytes already
    // buffered here likely arrived while this UART was still transmitting.
    const int queuedAtTxEnd = Serial1.available();
    if (queuedAtTxEnd > queuedBefore) rxWhileSending_ += queuedAtTxEnd - queuedBefore;
    return written;
}

bool Rs485::receive(Frame &message) {
    const uint8_t direction = fixture_ ? requestDirection : replyDirection;
    if (used_ && !Serial1.available() && millis() - lastByte_ >= 15) {
        if (used_ >= 2 && bytes_[1] == direction) ++errors_;
        used_ = 0;
    }
    // Bound service time so noise on RS485 cannot starve the CAN fixture.
    for (unsigned remaining = 48; remaining; --remaining) {
        const int byte = Serial1.read();
        if (byte < 0) break;
        lastByte_ = millis();
        if (rxBytes_ < sizeof(rxPrefix_)) rxPrefix_[rxBytes_] = static_cast<uint8_t>(byte);
        ++rxBytes_;
        if (used_ == 0 && byte != sync) continue;
        if (used_ == 1 && byte != requestDirection && byte != replyDirection) {
            used_ = byte == sync ? 1 : 0;
            continue;
        }
        bytes_[used_++] = byte;
        if (used_ != frameSize) continue;
        used_ = 0;
        const uint16_t actual = (uint16_t(bytes_[frameSize - 2]) << 8) | bytes_[frameSize - 1];
        if (actual == crc16(bytes_ + 1, frameSize - 3)) {
            if (bytes_[1] == direction) {
                ++validFrames_;
                message = decode(bytes_ + 2);
                return true;
            }
            ++oppositeFrames_;
            continue;
        }
        if (bytes_[1] == direction) ++errors_;
        // Retain any later sync prefix when a byte was lost or inserted.
        for (unsigned i = 1; i < frameSize; ++i) {
            if (bytes_[i] == sync && (i + 1 == frameSize || bytes_[i + 1] == requestDirection || bytes_[i + 1] == replyDirection)) {
                used_ = frameSize - i;
                memmove(bytes_, bytes_ + i, used_);
                break;
            }
        }
    }
    return false;
}

void Rs485::logRx() const {
    Serial0.printf("[rs485] %s RX | bytes=%lu during_tx=%lu valid=%lu opposite=%lu CRC/incomplete=%lu UART=%lu\r\n",
                   fixture_ ? "SLAVE" : "MASTER", static_cast<unsigned long>(rxBytes_),
                   static_cast<unsigned long>(rxWhileSending_), static_cast<unsigned long>(validFrames_),
                   static_cast<unsigned long>(oppositeFrames_), static_cast<unsigned long>(errors_),
                   static_cast<unsigned long>(uartErrors()));
    if (!rxBytes_) return;
    char prefix[sizeof(rxPrefix_) * 3 + 1]{};
    const unsigned length = min(rxBytes_, static_cast<uint32_t>(sizeof(rxPrefix_)));
    for (unsigned i = 0; i < length; ++i) {
        snprintf(prefix + i * 3, 4, "%02X ", static_cast<unsigned>(rxPrefix_[i]));
    }
    Serial0.printf("[rs485] First RX bytes | %s\r\n", prefix);
}
}
