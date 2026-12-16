#include "industry.h"
#include "fieldbus.h"
#include "pins.h"

#include <ETH.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <esp_twai.h>
#include <esp_twai_onchip.h>
#include <lwip/sockets.h>

#include <atomic>

#if !CONFIG_IDF_TARGET_ESP32S31 || !CONFIG_ETH_USE_ESP32_EMAC || ARDUINO_USB_MODE != 1 || ARDUINO_USB_CDC_ON_BOOT
#error "Select ESP32-S31 with the internal EMAC and USB CDC on boot disabled"
#endif

namespace industry {
checks::Outcome udpBenchmark(IPAddress ip, IPAddress peer, unsigned speed);

namespace {
static_assert(ETH_RMII_TX0 == pins::ethTxd0 && ETH_RMII_TX1 == pins::ethTxd1 &&
              ETH_RMII_TX2 == pins::ethTxd2 && ETH_RMII_TX3 == pins::ethTxd3 &&
              ETH_RMII_TX_CTL == pins::ethTxCtl && ETH_RMII_TX_CLK == pins::ethTxClk &&
              ETH_RMII_RX_CLK == pins::ethRxClk && ETH_RMII_RX_CTL == pins::ethRxCtl &&
              ETH_RMII_RX0 == pins::ethRxd0 && ETH_RMII_RX1 == pins::ethRxd1 &&
              ETH_RMII_RX2 == pins::ethRxd2 && ETH_RMII_RX3 == pins::ethRxd3,
              "The core RGMII IOMUX must match the industrial connector");

constexpr uint16_t fixturePort = 8080;
constexpr char discoverPrefix[] = "NM-S31-DISCOVER ";
constexpr char offerPrefix[] = "NM-S31-OFFER ";
constexpr char tcpHello[] = "NM-S31-ETH/1\n";
constexpr size_t transferSize = 2 * 1024 * 1024;
constexpr uint32_t transferTimeoutMs = 15000;
constexpr uint32_t linkTimeoutMs = 20000;
constexpr uint32_t dhcpTimeoutMs = 20000;

bool ethernetStarted = false;
unsigned advertisedSpeed = 0;
bool advertisementKnown = true;
bool ethernetRestartFailed = false;

void logEthernetEvent(arduino_event_id_t event) {
    const char *message;
    switch (event) {
        case ARDUINO_EVENT_ETH_START: message = "Driver START"; break;
        case ARDUINO_EVENT_ETH_STOP: message = "Driver STOP"; break;
        case ARDUINO_EVENT_ETH_CONNECTED: message = "Link CONNECTED"; break;
        case ARDUINO_EVENT_ETH_DISCONNECTED: message = "Link DISCONNECTED"; break;
        case ARDUINO_EVENT_ETH_GOT_IP: message = "IPv4 GOT_IP"; break;
        case ARDUINO_EVENT_ETH_LOST_IP: message = "IPv4 LOST_IP"; break;
        default: return;
    }
    char line[80];
    const int length = snprintf(line, sizeof(line), "[eth] %s (uptime %lu ms)\r\n",
                                message, static_cast<unsigned long>(millis()));
    if (length > 0 && static_cast<size_t>(length) < sizeof(line)) {
        Serial0.write(reinterpret_cast<const uint8_t *>(line), length);
    }
}

esp_err_t readPhyRegister(uint32_t address, uint32_t &value) {
    esp_eth_phy_reg_rw_data_t reg{address, &value};
    return esp_eth_ioctl(ETH.handle(), ETH_CMD_READ_PHY_REG, &reg);
}

esp_err_t writePhyRegister(uint32_t address, uint32_t value) {
    esp_eth_phy_reg_rw_data_t reg{address, &value};
    return esp_eth_ioctl(ETH.handle(), ETH_CMD_WRITE_PHY_REG, &reg);
}

void logPhyStatus() {
    uint32_t control, status;
    esp_err_t err = readPhyRegister(0, control);
    // BMSR link status is latched low. A second read reports current carrier.
    if (err == ESP_OK) err = readPhyRegister(1, status);
    if (err == ESP_OK) err = readPhyRegister(1, status);
    if (err != ESP_OK) {
        Serial0.printf("[eth] MDIO status read failed: %s\r\n", esp_err_to_name(err));
        return;
    }
    if (control == 0xffff || status == 0xffff || (control == 0 && status == 0)) {
        Serial0.printf("[eth] MDIO invalid: BMCR=0x%04lX BMSR=0x%04lX\r\n",
                       static_cast<unsigned long>(control), static_cast<unsigned long>(status));
        return;
    }
    Serial0.printf("[eth] MDIO BMCR=0x%04lX BMSR=0x%04lX carrier=%s autoneg=%s complete=%s powerdown=%s isolate=%s\r\n",
                   static_cast<unsigned long>(control), static_cast<unsigned long>(status),
                   status & (1u << 2) ? "up" : "down", control & (1u << 12) ? "on" : "off",
                   status & (1u << 5) ? "yes" : "no", control & (1u << 11) ? "yes" : "no",
                   control & (1u << 10) ? "yes" : "no");
}

void logDhcpStatus() {
    esp_netif_dhcp_status_t status;
    const esp_err_t err = esp_netif_dhcpc_get_status(ETH.netif(), &status);
    if (err != ESP_OK) {
        Serial0.printf("[eth] DHCP client status unavailable: %s\r\n", esp_err_to_name(err));
        return;
    }
    const char *state = status == ESP_NETIF_DHCP_STARTED ? "started" :
                        status == ESP_NETIF_DHCP_STOPPED ? "stopped" : "initializing";
    Serial0.printf("[eth] DHCP client=%s, IPv4=%s\r\n", state, ETH.localIP().toString().c_str());
}

bool startEthernet() {
    if (ethernetStarted) {
        Serial0.println("[eth] Reusing running Ethernet interface");
        return true;
    }
    // Register once. Events remain useful between runs, including cable reconnects.
    static const auto events = Network.onEvent(logEthernetEvent);
    (void)events;
    Serial0.printf("[eth] Starting YT8531DC RGMII, auto PHY address, MDC=%d MDIO=%d RESET_N=%d\r\n",
                   pins::phyMdc, pins::phyMdio, pins::phyReset);
    pinMode(pins::phyReset, OUTPUT);
    digitalWrite(pins::phyReset, LOW);
    delay(20);
    digitalWrite(pins::phyReset, HIGH);
    delay(20);
    if (!ETH.begin(ETH_PHY_YT8531DC, ETH_PHY_ADDR_AUTO, pins::phyMdc, pins::phyMdio,
                   pins::phyReset, EMAC_CLK_EXT_IN)) return false;
    ethernetStarted = true;
    Serial0.printf("[eth] Driver initialized, PHY addr=%lu MAC=%s\r\n",
                   static_cast<unsigned long>(ETH.phyAddr()), ETH.macAddress().c_str());
    return true;
}

// Keep both ends in auto-negotiation so the switch agrees on full duplex.
// Clause 22 ANAR controls 10/100 and 100BASE-T4. Register 9 controls 1000BASE-T.
esp_err_t advertiseEthernetSpeed(unsigned speed) {
    if (advertisementKnown && advertisedSpeed == speed) return ESP_OK;
    constexpr uint32_t speed10And100Mask = 0x01e0;
    constexpr uint32_t speed100T4 = 0x0200;
    constexpr uint32_t speed1000Mask = 0x0300;
    static uint32_t originalAnar = 0;
    static uint32_t originalGbcr = 0;
    static bool saved = false;
    const auto handle = ETH.handle();
    if (!saved) {
        esp_err_t err = readPhyRegister(4, originalAnar);
        if (err == ESP_OK) err = readPhyRegister(9, originalGbcr);
        if (err != ESP_OK) return err;
        if ((originalAnar & 0x1f) != 1 || originalGbcr == 0xffff) return ESP_ERR_INVALID_RESPONSE;
        saved = true;
    }
    uint32_t anar = originalAnar;
    uint32_t gbcr = originalGbcr;
    if (speed) {
        anar &= ~(speed10And100Mask | speed100T4);
        gbcr &= ~speed1000Mask;
        if (speed == 10) anar |= 0x0040;        // 10BASE-T full duplex
        else if (speed == 100) anar |= 0x0100;  // 100BASE-TX full duplex
        else gbcr |= 0x0200;                    // 1000BASE-T full duplex
    }
    // Give START time to reach the Arduino event handler before stopping the driver.
    uint32_t started = millis();
    while (!ETH.started() && millis() - started < 1000) delay(1);
    if (!ETH.started()) return ESP_ERR_INVALID_STATE;
    esp_err_t err = esp_eth_stop(handle);
    if (err != ESP_OK) return err;
    advertisementKnown = false;
    started = millis();
    while ((ETH.started() || ETH.linkUp()) && millis() - started < 1000) delay(1);
    if (ETH.started() || ETH.linkUp()) {
        esp_eth_start(handle);
        return ESP_ERR_TIMEOUT;
    }
    err = writePhyRegister(4, anar);
    if (err == ESP_OK) err = writePhyRegister(9, gbcr);
    uint32_t actualAnar = 0, actualGbcr = 0;
    if (err == ESP_OK) err = readPhyRegister(4, actualAnar);
    if (err == ESP_OK) err = readPhyRegister(9, actualGbcr);
    Serial0.printf("[eth] PHY advertisement ANAR=0x%04lX (want 0x%04lX) GBCR=0x%04lX (want 0x%04lX)\r\n",
                   static_cast<unsigned long>(actualAnar), static_cast<unsigned long>(anar),
                   static_cast<unsigned long>(actualGbcr), static_cast<unsigned long>(gbcr));
    if (err == ESP_OK && (((actualAnar ^ anar) & (speed10And100Mask | speed100T4)) != 0 ||
                          ((actualGbcr ^ gbcr) & speed1000Mask) != 0)) {
        err = ESP_ERR_INVALID_RESPONSE;
    }
    const esp_err_t restarted = esp_eth_start(handle);
    if (restarted != ESP_OK) {
        ethernetRestartFailed = true;
        Serial0.printf("[eth] Driver restart failed: %s; reboot before retry\r\n", esp_err_to_name(restarted));
        return restarted;
    }
    if (err == ESP_OK) {
        advertisedSpeed = speed;
        advertisementKnown = true;
    }
    return err;
}

IPAddress discoverFixture(IPAddress ip) {
    const IPAddress mask = ETH.subnetMask();
    IPAddress broadcast;
    for (int i = 0; i < 4; ++i) broadcast[i] = ip[i] | static_cast<uint8_t>(~mask[i]);
    const int udp = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (udp < 0) {
        Serial0.printf("[eth] UDP discovery socket failed, errno=%d\r\n", errno);
        return {};
    }
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = static_cast<uint32_t>(ip);
    const int enabled = 1;
    if (setsockopt(udp, SOL_SOCKET, SO_BROADCAST, &enabled, sizeof(enabled)) != 0 ||
        bind(udp, reinterpret_cast<sockaddr *>(&local), sizeof(local)) != 0) {
        Serial0.printf("[eth] UDP discovery setup failed, errno=%d\r\n", errno);
        close(udp);
        return {};
    }
    sockaddr_in target{};
    target.sin_family = AF_INET;
    target.sin_port = htons(fixturePort);
    target.sin_addr.s_addr = static_cast<uint32_t>(broadcast);
    Serial0.printf("[eth] UDP discovery broadcast %s:%u\r\n", broadcast.toString().c_str(), fixturePort);

    const auto nonce = static_cast<unsigned long>(esp_random());
    char probe[32];
    char expected[32];
    const int probeLength = snprintf(probe, sizeof(probe), "%s%08lX", discoverPrefix, nonce);
    const int expectedLength = snprintf(expected, sizeof(expected), "%s%08lX", offerPrefix, nonce);
    const uint32_t started = millis();
    uint32_t lastProbe = started - 500;
    while (ETH.linkUp() && millis() - started < 5000) {
        const uint32_t now = millis();
        if (now - lastProbe >= 500) {
            lastProbe = now;
            if (sendto(udp, probe, probeLength, MSG_DONTWAIT, reinterpret_cast<sockaddr *>(&target), sizeof(target)) < 0) {
                Serial0.printf("[eth] Discovery send failed, errno=%d\r\n", errno);
            }
        }
        char received[32];
        sockaddr_in source{};
        socklen_t sourceLength = sizeof(source);
        const int length = recvfrom(udp, received, sizeof(received), MSG_DONTWAIT,
                                    reinterpret_cast<sockaddr *>(&source), &sourceLength);
        if (source.sin_port == htons(fixturePort) && length == expectedLength &&
            memcmp(received, expected, expectedLength) == 0) {
            close(udp);
            IPAddress peer(source.sin_addr.s_addr);
            Serial0.printf("[eth] PC fixture answered from %s:%u\r\n", peer.toString().c_str(), fixturePort);
            return peer;
        }
        delay(1);
    }
    close(udp);
    return {};
}

struct FixtureRead {
    unsigned calls = 0;
    unsigned waits = 0;
    int64_t waitUs = 0;
    size_t bytes = 0;
    int socketError = 0;
    const char *failure = "deadline exceeded";
};

bool readFixture(int fd, uint8_t *data, size_t size, uint32_t started, FixtureRead &stats) {
    size_t offset = 0;
    while (offset < size) {
        if (!ETH.linkUp()) {
            stats.failure = "link down";
            return false;
        }
        const uint32_t elapsed = millis() - started;
        if (elapsed >= transferTimeoutMs) return false;
        ++stats.calls;
        const int count = recv(fd, data + offset, size - offset, MSG_DONTWAIT);
        if (count > 0) {
            offset += count;
            stats.bytes += count;
            continue;
        }
        if (count == 0) {
            stats.failure = "peer closed";
            return false;
        }
        const int err = errno;
        if (err == EINTR) continue;
        if (err != EAGAIN && err != EWOULDBLOCK) {
            stats.failure = "recv failed";
            stats.socketError = err;
            return false;
        }
        // Recheck the link periodically while preserving the whole-transfer deadline.
        const uint32_t waitMs = min(uint32_t(100), transferTimeoutMs - elapsed);
        timeval timeout{0, static_cast<long>(waitMs * 1000)};
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(fd, &readable);
        const int64_t before = esp_timer_get_time();
        const int ready = select(fd + 1, &readable, nullptr, nullptr, &timeout);
        const int selectError = ready < 0 ? errno : 0;
        stats.waitUs += esp_timer_get_time() - before;
        ++stats.waits;
        if (ready < 0 && selectError != EINTR) {
            stats.failure = "select failed";
            stats.socketError = selectError;
            return false;
        }
    }
    return true;
}

struct FixtureWrite {
    size_t bytes = 0;
    int socketError = 0;
    const char *failure = nullptr;
};

FixtureWrite writeFixture(int socketFd, const uint8_t *data, size_t size, uint32_t started) {
    FixtureWrite result;
    while (result.bytes < size) {
        if (!ETH.linkUp()) {
            result.failure = "link down";
            break;
        }
        if (millis() - started >= transferTimeoutMs) {
            result.failure = "deadline exceeded";
            break;
        }
        const int count = send(socketFd, data + result.bytes, size - result.bytes, MSG_DONTWAIT);
        if (count > 0) {
            result.bytes += count;
            continue;
        }
        const int err = count < 0 ? errno : 0;
        if (err == EAGAIN || err == EWOULDBLOCK || err == EINTR || err == ENOBUFS || err == ENOMEM) {
            delay(1);
            continue;
        }
        result.failure = "socket send failed";
        result.socketError = err;
        break;
    }
    return result;
}

checks::Outcome measureFixture(IPAddress ip, IPAddress peer, unsigned speed) {
    NetworkClient client;
    checks::Outcome result{false, {}};
    const String address = ip.toString();
    const String fixture = peer.toString();
    const auto failure = [&](const char *reason) {
        snprintf(result.detail, sizeof(result.detail), "IP %s\n%s", address.c_str(), reason);
        return result;
    };
    if (!client.connect(peer, fixturePort, 3000)) return failure("Fixture TCP connect failed");
    const int socketFd = client.fd();
    if (socketFd < 0 || socketFd >= LWIP_SELECT_MAXNFDS) return failure("Fixture socket out of range");
    Serial0.printf("[eth] TCP connected to %s:%u\r\n", fixture.c_str(), fixturePort);
    if (client.write(reinterpret_cast<const uint8_t *>(tcpHello), sizeof(tcpHello) - 1) != sizeof(tcpHello) - 1) {
        return failure("TCP handshake failed");
    }
    uint8_t ack = 0;
    FixtureRead controlRead;
    if (!readFixture(socketFd, &ack, 1, millis(), controlRead) || ack != 'R') {
        return failure("No TCP handshake R from PC");
    }
    Serial0.println("[eth] Handshake R received; uploading 2097152 bytes");

    uint8_t block[2048];
    for (size_t i = 0; i < sizeof(block); ++i) block[i] = static_cast<uint8_t>(i);
    char status[96];
    snprintf(status, sizeof(status), "IP %s\nPC %s\nSending 2 MiB", address.c_str(), fixture.c_str());
    progress(status);
    uint32_t started = millis();
    int64_t time = esp_timer_get_time();
    for (size_t n = 0; n < transferSize; n += sizeof(block)) {
        const auto sent = writeFixture(socketFd, block, sizeof(block), started);
        if (sent.failure) {
            const auto queued = static_cast<unsigned>(n + sent.bytes);
            Serial0.printf("[eth] TCP upload: %s, queued %u/%u bytes, elapsed %lu ms, errno=%d\r\n",
                           sent.failure, queued, static_cast<unsigned>(transferSize),
                           static_cast<unsigned long>(millis() - started), sent.socketError);
            char detail[86];
            snprintf(detail, sizeof(detail), "Upload: %s\nQueued %u/%u B", sent.failure,
                     queued, static_cast<unsigned>(transferSize));
            return failure(detail);
        }
    }
    const int64_t uploadQueued = esp_timer_get_time();
    Serial0.println("[eth] Upload queued; waiting for PC verification U");
    if (!readFixture(socketFd, &ack, 1, started, controlRead)) return failure("Upload verification U missing");
    if (ack != 'U') {
        Serial0.printf("[eth] Unexpected upload reply: 0x%02X\r\n", ack);
        return failure("Unexpected upload verification");
    }
    const int64_t uploadVerified = esp_timer_get_time();
    const double upload = transferSize * 8.0 / max(int64_t(1), uploadVerified - time);
    Serial0.printf("[eth] TX queue %.2f ms, wait for U %.2f ms\r\n",
                   (uploadQueued - time) / 1000.0, (uploadVerified - uploadQueued) / 1000.0);
    snprintf(status, sizeof(status), "IP %s\nPC %s\nReceiving 2 MiB", address.c_str(), fixture.c_str());
    progress(status);
    started = millis();
    time = esp_timer_get_time();
    if (client.write('D') != 1) return failure("TCP download request failed");
    static uint8_t rxBlock[8192];
    FixtureRead downloadRead;
    int64_t verifyUs = 0;
    const auto logDownload = [&] {
        Serial0.printf("[eth] RX %u/%u B in %.2f ms | recv=%u waits=%u wait=%.2f ms verify=%.2f ms\r\n",
                       static_cast<unsigned>(downloadRead.bytes), static_cast<unsigned>(transferSize),
                       (esp_timer_get_time() - time) / 1000.0, downloadRead.calls, downloadRead.waits,
                       downloadRead.waitUs / 1000.0, verifyUs / 1000.0);
    };
    for (size_t n = 0; n < transferSize; n += sizeof(rxBlock)) {
        const size_t chunk = min(sizeof(rxBlock), transferSize - n);
        if (!readFixture(socketFd, rxBlock, chunk, started, downloadRead)) {
            logDownload();
            Serial0.printf("[eth] RX: %s, errno=%d\r\n", downloadRead.failure, downloadRead.socketError);
            return failure("TCP download failed");
        }
        const int64_t before = esp_timer_get_time();
        for (size_t i = 0; i < chunk; ++i) {
            if (rxBlock[i] != static_cast<uint8_t>(255 - ((n + i) & 0xff))) {
                verifyUs += esp_timer_get_time() - before;
                logDownload();
                Serial0.printf("[eth] RX mismatch at byte %u\r\n", static_cast<unsigned>(n + i));
                return failure("TCP download data mismatch");
            }
        }
        verifyUs += esp_timer_get_time() - before;
    }
    const double download = transferSize * 8.0 / max(int64_t(1), esp_timer_get_time() - time);
    if (client.write('V') != 1) return failure("TCP verification reply failed");
    logDownload();
    Serial0.printf("[eth] TCP PASS | DUT %s | PC %s | %u Mb/s full duplex | TX %.1f / RX %.1f Mb/s | 2 MiB each\r\n",
                   address.c_str(), fixture.c_str(), speed, upload, download);
    result.ok = true;
    snprintf(result.detail, sizeof(result.detail), "IP %s\nPC %s\nLink %u Mb/s FD\nT%.1f R%.1f Mb/s",
             address.c_str(), fixture.c_str(), speed, upload, download);
    return result;
}
constexpr uint32_t canRequest = 0x531;
constexpr uint32_t canReply = 0x532;
constexpr uint32_t canBitrate = 500000;
constexpr uint32_t rs485Baud = 9600;

checks::Outcome error(const char *action, esp_err_t status) {
    checks::Outcome result{false, {}};
    snprintf(result.detail, sizeof(result.detail), "%s: %s", action, esp_err_to_name(status));
    return result;
}

void idle() {
    delay(1);
}

struct CanExchange {
    uint8_t token[4] = {};
    twai_frame_t tx = {};
    std::atomic<uint32_t> acked{0};
    std::atomic<uint32_t> answered{0};
};
static_assert(std::atomic<uint32_t>::is_always_lock_free);

bool ARDUINO_ISR_ATTR onCanTx(twai_node_handle_t, const twai_tx_done_event_data_t *event, void *context) {
    static_cast<CanExchange *>(context)->acked.store(event->is_tx_success, std::memory_order_relaxed);
    return false;
}

bool ARDUINO_ISR_ATTR onCanRx(twai_node_handle_t node, const twai_rx_done_event_data_t *, void *context) {
    uint8_t bytes[8];
    twai_frame_t frame{};
    frame.buffer = bytes;
    frame.buffer_len = sizeof(bytes);
    if (twai_node_receive_from_isr(node, &frame) == ESP_OK && frame.header.id == canReply &&
        !frame.header.ide && !frame.header.rtr && !frame.header.fdf && frame.header.dlc == 4) {
        auto &exchange = *static_cast<CanExchange *>(context);
        if (memcmp(bytes, exchange.token, sizeof(exchange.token)) == 0) {
            exchange.answered.store(1, std::memory_order_relaxed);
        }
    }
    return false;
}
}

checks::Outcome ethernetAtSpeed(unsigned requestedSpeed) {
    if (requestedSpeed != 0 && requestedSpeed != 10 && requestedSpeed != 100 && requestedSpeed != 1000) {
        return {false, "Unsupported Ethernet speed"};
    }
    if (ethernetRestartFailed) return {false, "Ethernet restart failed; reboot before retry"};
    if (!startEthernet()) return {false, "YT8531DC RGMII/MDIO setup failed"};
    const unsigned expectedSpeed = requestedSpeed ? requestedSpeed : 1000;
    Serial0.printf("[eth] Target %u Mb/s full duplex (%s)\r\n", expectedSpeed,
                   requestedSpeed ? "restricted PHY advertisement" : "factory test");
    const esp_err_t configured = advertiseEthernetSpeed(requestedSpeed);
    if (configured != ESP_OK) return error("PHY speed setup", configured);

    Serial0.println("[eth] Waiting for PHY carrier (20 s)");
    progress("Waiting for PHY link");
    uint32_t start = millis();
    uint32_t lastLog = start - 5000;
    while (!ETH.linkUp() && millis() - start < linkTimeoutMs) {
        const uint32_t now = millis();
        if (now - lastLog >= 5000) {
            lastLog = now;
            Serial0.printf("[eth] Carrier wait %lu ms\r\n", static_cast<unsigned long>(now - start));
            logPhyStatus();
        }
        idle();
    }
    if (!ETH.linkUp()) {
        logPhyStatus();
        return {false, "PHY link timeout (20 s)\nDHCP not reached"};
    }
    const unsigned speed = ETH.linkSpeed();
    const bool fullDuplex = ETH.fullDuplex();
    Serial0.printf("[eth] Negotiated %u Mb/s %s duplex\r\n", speed, fullDuplex ? "full" : "half");
    logPhyStatus();
    if (speed != expectedSpeed || !fullDuplex) {
        checks::Outcome outcome{false, {}};
        snprintf(outcome.detail, sizeof(outcome.detail), "Link %u Mb/s %s duplex\nNeed %u Mb/s FD",
                 speed, fullDuplex ? "full" : "half", expectedSpeed);
        return outcome;
    }

    Serial0.println("[eth] Waiting for DHCP IPv4 lease (20 s)");
    char prompt[96];
    snprintf(prompt, sizeof(prompt), "Link %u Mb/s FD\nWaiting for DHCP", speed);
    progress(prompt);
    start = millis();
    lastLog = start - 4000;
    while (ETH.linkUp() && !ETH.hasIP() && millis() - start < dhcpTimeoutMs) {
        const uint32_t now = millis();
        if (now - lastLog >= 4000) {
            lastLog = now;
            logDhcpStatus();
        }
        idle();
    }
    if (!ETH.linkUp()) return {false, "Link dropped during DHCP"};
    if (!ETH.hasIP()) {
        logDhcpStatus();
        return {false, "Link up\nDHCP timed out (20 s)"};
    }

    const IPAddress ip = ETH.localIP();
    Serial0.printf("[eth] IPv4 %s mask %s gateway %s\r\n", ip.toString().c_str(),
                   ETH.subnetMask().toString().c_str(), ETH.gatewayIP().toString().c_str());
    snprintf(prompt, sizeof(prompt), "IP %s\nLink %u Mb/s FD\nFinding PC fixture", ip.toString().c_str(), speed);
    progress(prompt);
    const IPAddress peer = discoverFixture(ip);
    if (peer == IPAddress()) {
        checks::Outcome outcome{false, {}};
        snprintf(outcome.detail, sizeof(outcome.detail), "IP %s\n%s", ip.toString().c_str(),
                 ETH.linkUp() ? "PC fixture not found" : "Link dropped during discovery");
        return outcome;
    }
    const auto tcp = measureFixture(ip, peer, speed);
    if (!tcp.ok) Serial0.println("[eth] TCP FAIL");
    const auto udp = udpBenchmark(ip, peer, speed);
    checks::Outcome result{tcp.ok && udp.ok, {}};
    snprintf(result.detail, sizeof(result.detail), "TCP %s\n%s\nUDP %s\n%s",
             tcp.ok ? "PASS" : "FAIL", tcp.detail, udp.ok ? "PASS" : "FAIL", udp.detail);
    return result;
}

checks::Outcome ethernet() {
    return ethernetAtSpeed(0);
}

checks::Outcome canEcho() {
    // The SDK retains frame pointers until TX completes. Keep storage valid through disable/delete.
    static CanExchange exchange;
    static twai_node_handle_t node = nullptr;
    if (node) return {false, "Previous TWAI cleanup failed. Reboot before retry"};
    exchange.acked.store(0, std::memory_order_relaxed);
    exchange.answered.store(0, std::memory_order_relaxed);
    esp_fill_random(exchange.token, sizeof(exchange.token));
    exchange.tx.header.id = canRequest;
    exchange.tx.header.dlc = sizeof(exchange.token);
    exchange.tx.buffer = exchange.token;
    exchange.tx.buffer_len = sizeof(exchange.token);

    twai_onchip_node_config_t config{};
    config.io_cfg.tx = static_cast<gpio_num_t>(pins::canTx);
    config.io_cfg.rx = static_cast<gpio_num_t>(pins::canRx);
    config.io_cfg.quanta_clk_out = GPIO_NUM_NC;
    config.io_cfg.bus_off_indicator = GPIO_NUM_NC;
    config.bit_timing.bitrate = canBitrate;
    config.fail_retry_cnt = 0;
    config.tx_queue_depth = 1;
    config.flags.no_receive_rtr = true;
    esp_err_t status = twai_new_node_onchip(&config, &node);
    if (status != ESP_OK) return error("TWAI create", status);

    twai_event_callbacks_t callbacks{};
    callbacks.on_tx_done = onCanTx;
    callbacks.on_rx_done = onCanRx;
    status = twai_node_register_event_callbacks(node, &callbacks, &exchange);
    if (status == ESP_OK) status = twai_node_enable(node);
    checks::Outcome outcome = error("TWAI start", status);
    if (status == ESP_OK) {
        Serial0.println("Classical CAN 500 kbit/s: peer must echo 0x531 on 0x532 (5 s).");
        status = twai_node_transmit(node, &exchange.tx, 100);
        if (status == ESP_OK) {
            const uint32_t start = millis();
            while (millis() - start < 5000) {
                if (exchange.acked.load(std::memory_order_relaxed) &&
                    exchange.answered.load(std::memory_order_relaxed)) break;
                idle();
            }
            if (!exchange.acked.load(std::memory_order_relaxed)) {
                outcome = {false, "CAN TX was not acknowledged. Check peer, RX and termination"};
            } else if (!exchange.answered.load(std::memory_order_relaxed)) {
                outcome = {false, "No matching CAN response on 0x532"};
            } else {
                outcome = {true, "CAN TX acknowledged and four-byte peer response matched"};
            }
        } else {
            outcome = error("TWAI transmit", status);
        }
        const esp_err_t disabled = twai_node_disable(node);
        if (disabled != ESP_OK) return error("TWAI disable", disabled);
    }
    const esp_err_t deleted = twai_node_delete(node);
    if (deleted != ESP_OK) return error("TWAI delete", deleted);
    node = nullptr;
    return outcome;
}

checks::Outcome rs485Echo() {
    Serial1.begin(rs485Baud, SERIAL_8N1, pins::rs485Rx, pins::rs485Tx);
    if (!Serial1) {
        fieldbus::Rs485::setReceiveIdle();
        return {false, "RS485 UART setup failed"};
    }
    // Q3 implements bit-level direction control. No RTS or DE GPIO is used.
    char request[20];
    char expected[20];
    const unsigned long token = esp_random();
    snprintf(request, sizeof(request), "REQ %08lX\n", token);
    snprintf(expected, sizeof(expected), "ACK %08lX", token);
    Serial0.printf("RS485 9600 8N1: sending %sPeer must reply ACK with the same token (5 s).\r\n", request);
    const size_t length = strlen(request);
    const size_t written = Serial1.write(reinterpret_cast<const uint8_t *>(request), length);
    Serial1.flush(true);

    checks::Outcome outcome{false, "No matching RS485 peer response"};
    if (written != length) {
        outcome = {false, "RS485 UART write failed"};
    } else {
        char reply[20];
        size_t offset = 0;
        bool overflow = false;
        const uint32_t start = millis();
        while (millis() - start < 5000) {
            const int byte = Serial1.read();
            if (byte == '\n') {
                reply[offset] = '\0';
                if (!overflow && strcmp(reply, expected) == 0) {
                    outcome = {true, "RS485 request and peer ACK token matched"};
                    break;
                }
                offset = 0;
                overflow = false;
            } else if (byte >= 0 && byte != '\r' && !overflow) {
                if (offset == sizeof(reply) - 1) overflow = true;
                else reply[offset++] = static_cast<char>(byte);
            }
            idle();
        }
    }
    Serial1.end();
    fieldbus::Rs485::setReceiveIdle();
    return outcome;
}
}
