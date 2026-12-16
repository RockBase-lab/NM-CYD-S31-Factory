#include "industry.h"

#include <ETH.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <lwip/sockets.h>
#include <lwip/tcpip.h>
#include <lwip/udp.h>

#if !LWIP_TCPIP_CORE_LOCKING
#error "The industrial UDP benchmark requires lwIP core locking"
#endif

namespace industry {
namespace {
constexpr uint16_t controlPort = 8080;
constexpr uint16_t udpPort = 8081;
constexpr size_t packetSize = 1400;
constexpr uint32_t maxPackets = 300000000 / (packetSize * 8);
constexpr uint32_t receiveTimeoutUs = 4000000;
constexpr uint32_t drainUs = 100000;
constexpr double minimumFastUdpMbps = 70.0;
constexpr char hello[] = "NM-S31-UDP/1\n";

struct SendTotals {
    uint32_t sent = 0;
    uint32_t duration = 0;
};

struct ReceiveTotals {
    uint32_t unique = 0;
    uint32_t reordered = 0;
    uint32_t duplicates = 0;
    uint32_t duration = 0;
};

struct UdpSocket {
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    ~UdpSocket() { stop(); }

    void stop() {
        if (fd < 0) return;
        close(fd);
        fd = -1;
    }
};

bool sendControl(NetworkClient &client, const void *data, size_t size) {
    return client.write(static_cast<const uint8_t *>(data), size) == size;
}

bool readControl(int fd, void *data, size_t size) {
    if (fd < 0 || fd >= LWIP_SELECT_MAXNFDS) return false;
    auto *bytes = static_cast<uint8_t *>(data);
    const int64_t deadline = esp_timer_get_time() + receiveTimeoutUs;
    while (size && ETH.linkUp()) {
        const int64_t remaining = deadline - esp_timer_get_time();
        if (remaining <= 0) return false;
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(fd, &readable);
        timeval timeout{static_cast<long>(remaining / 1000000), static_cast<long>(remaining % 1000000)};
        const int ready = select(fd + 1, &readable, nullptr, nullptr, &timeout);
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0) return false;
        const int received = recv(fd, bytes, size, MSG_DONTWAIT);
        if (received < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;
        if (received <= 0) return false;
        bytes += received;
        size -= received;
    }
    return size == 0;
}

SendTotals sendPackets(int fd, const sockaddr_in &target, uint32_t token, uint32_t count, unsigned rate) {
    uint32_t packet[packetSize / sizeof(uint32_t)]{};
    packet[0] = htonl(token);
    SendTotals result;
    const int64_t started = esp_timer_get_time();
    for (uint32_t seq = 0; seq < count; ++seq) {
        // Match the fixture's nominal one-ms batches.
        const int64_t due = started + (uint64_t(seq) * packetSize * 8 / (rate * 1000)) * 1000;
        while (esp_timer_get_time() < due) delay(1);
        if (!ETH.linkUp() || esp_timer_get_time() - started >= receiveTimeoutUs - 500000) break;
        packet[1] = htonl(seq);
        if (sendto(fd, packet, sizeof(packet), MSG_DONTWAIT,
                   reinterpret_cast<const sockaddr *>(&target), sizeof(target)) == sizeof(packet)) {
            ++result.sent;
        }
    }
    result.duration = max(int64_t(1), esp_timer_get_time() - started);
    return result;
}

class UdpDownload {
public:
    UdpDownload(uint32_t token, uint32_t count) : token_(token), count_(count) {
        // Factory tests run serially. Keep the bitmap off the Arduino loop stack.
        memset(seen_, 0, (count + 7) / 8);
    }

    ~UdpDownload() { stop(); }

    err_t start(IPAddress ip, IPAddress peer, uint16_t port) {
        ip_addr_t local{}, remote{};
        ip_addr_set_ip4_u32_val(local, static_cast<uint32_t>(ip));
        ip_addr_set_ip4_u32_val(remote, static_cast<uint32_t>(peer));

        LOCK_TCPIP_CORE();
        pcb_ = udp_new_ip_type(IPADDR_TYPE_V4);
        err_t status = pcb_ ? udp_bind(pcb_, &local, port) : ERR_MEM;
        if (status == ERR_OK) status = udp_connect(pcb_, &remote, udpPort);
        if (status == ERR_OK) {
            udp_recv(pcb_, onPacket, this);
        } else {
            removeLocked();
        }
        UNLOCK_TCPIP_CORE();
        return status;
    }

    ReceiveTotals finish() {
        stop();
        result_.duration = last_ - first_;
        Serial0.printf("[eth] UDP RX callback | packets=%u ignored=%u span=%.2f ms\r\n",
                       static_cast<unsigned>(packets_), static_cast<unsigned>(ignored_),
                       result_.duration / 1000.0);
        return result_;
    }

private:
    static void onPacket(void *arg, udp_pcb *, pbuf *packet, const ip_addr_t *, uint16_t) {
        auto &self = *static_cast<UdpDownload *>(arg);
        uint32_t header[2];
        const bool validHeader = packet->tot_len == packetSize &&
            pbuf_copy_partial(packet, header, sizeof(header), 0) == sizeof(header);
        pbuf_free(packet);
        ++self.packets_;
        if (!validHeader || ntohl(header[0]) != self.token_ || ntohl(header[1]) >= self.count_) {
            ++self.ignored_;
            return;
        }
        const uint32_t seq = ntohl(header[1]);
        const uint8_t mask = 1u << (seq % 8);
        if (seen_[seq / 8] & mask) {
            ++self.result_.duplicates;
            return;
        }
        seen_[seq / 8] |= mask;
        if (seq < self.highest_) ++self.result_.reordered;
        self.highest_ = max(self.highest_, seq);
        self.last_ = esp_timer_get_time();
        if (!self.result_.unique) self.first_ = self.last_;
        ++self.result_.unique;
    }

    void stop() {
        if (!pcb_) return;
        LOCK_TCPIP_CORE();
        removeLocked();
        UNLOCK_TCPIP_CORE();
    }

    void removeLocked() {
        if (!pcb_) return;
        udp_remove(pcb_);
        pcb_ = nullptr;
    }

    inline static uint8_t seen_[(maxPackets + 7) / 8];
    udp_pcb *pcb_ = nullptr;
    const uint32_t token_;
    const uint32_t count_;
    ReceiveTotals result_;
    uint32_t highest_ = 0;
    uint32_t packets_ = 0;
    uint32_t ignored_ = 0;
    int64_t first_ = 0;
    int64_t last_ = 0;
};

double logUdp(const char *direction, uint32_t count, const SendTotals &tx, const ReceiveTotals &rx) {
    const double mbps = rx.unique * packetSize * 8.0 / max(uint32_t(1), max(tx.duration, rx.duration));
    const double offered = tx.sent * packetSize * 8.0 / max(uint32_t(1), tx.duration);
    Serial0.printf("[eth] UDP %s %.1f Mb/s | offered=%.1f Mb/s | valid=%u/%u loss=%u local_drop=%u reordered=%u duplicate=%u\r\n",
                   direction, mbps, offered, static_cast<unsigned>(rx.unique), static_cast<unsigned>(count),
                   static_cast<unsigned>(tx.sent - rx.unique), static_cast<unsigned>(count - tx.sent),
                   static_cast<unsigned>(rx.reordered), static_cast<unsigned>(rx.duplicates));
    return mbps;
}
}

checks::Outcome udpBenchmark(IPAddress ip, IPAddress peer, unsigned speed) {
    const unsigned rate = speed == 10 ? 9 : speed == 100 ? 90 : 300;
    const uint32_t count = uint32_t(rate) * 1000000 / (packetSize * 8);
    const uint32_t token = esp_random();
    Serial0.printf("[eth] UDP target %u Mb/s, %u datagrams each direction at %u B\r\n",
                   rate, static_cast<unsigned>(count), static_cast<unsigned>(packetSize));
    progress("UDP throughput\nChecking PC fixture");
    NetworkClient client;
    if (!client.connect(peer, controlPort, 3000)) return {false, "UDP control connect failed"};
    UdpSocket udp;
    if (udp.fd < 0 || udp.fd >= LWIP_SELECT_MAXNFDS) return {false, "UDP socket unavailable"};
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = static_cast<uint32_t>(ip);
    socklen_t localSize = sizeof(local);
    if (bind(udp.fd, reinterpret_cast<const sockaddr *>(&local), localSize) ||
        getsockname(udp.fd, reinterpret_cast<sockaddr *>(&local), &localSize)) {
        return {false, "UDP local bind failed"};
    }
    sockaddr_in target{};
    target.sin_family = AF_INET;
    target.sin_port = htons(udpPort);
    target.sin_addr.s_addr = static_cast<uint32_t>(peer);
    if (connect(udp.fd, reinterpret_cast<const sockaddr *>(&target), sizeof(target))) {
        return {false, "UDP endpoint setup failed"};
    }
    const uint16_t localPort = ntohs(local.sin_port);
    const uint32_t request[] = {htonl(token), htonl(count), htonl(rate), htonl(localPort)};
    if (!sendControl(client, hello, sizeof(hello) - 1) || !sendControl(client, request, sizeof(request))) {
        return {false, "UDP control request failed"};
    }
    const int tcp = client.fd();
    char ack;
    if (!readControl(tcp, &ack, 1) || ack != 'R') return {false, "UDP fixture not ready (8081)"};
    progress("UDP upload");
    const auto upload = sendPackets(udp.fd, target, token, count, rate);
    const uint32_t sent[] = {htonl(upload.sent), htonl(upload.duration)};
    uint32_t report[4];
    if (!sendControl(client, sent, sizeof(sent)) || !readControl(tcp, report, sizeof(report))) {
        return {false, "UDP upload report missing"};
    }
    const ReceiveTotals uploadRx{ntohl(report[0]), ntohl(report[1]), ntohl(report[2]), ntohl(report[3])};
    if (uploadRx.unique > upload.sent) return {false, "Invalid UDP upload totals"};
    const double txMbps = logUdp("TX", count, upload, uploadRx);

    progress("UDP download");
    // The peer waits for D. Reuse the advertised port with a raw UDP PCB
    // before requesting the download, bypassing the socket receive mailbox.
    udp.stop();
    UdpDownload receiver(token, count);
    const err_t rxStatus = receiver.start(ip, peer, localPort);
    if (rxStatus != ERR_OK) {
        Serial0.printf("[eth] UDP RX setup failed | lwIP error=%d\r\n", rxStatus);
        return {false, "UDP RX PCB setup failed"};
    }
    uint32_t downloadReport[2];
    const bool haveReport = client.write('D') == 1 && readControl(tcp, downloadReport, sizeof(downloadReport));
    if (haveReport) delay(drainUs / 1000);
    const auto downloadRx = receiver.finish();
    if (!haveReport) return {false, "UDP download report missing"};
    const SendTotals download{ntohl(downloadReport[0]), ntohl(downloadReport[1])};
    if (!download.duration || downloadRx.unique > download.sent || download.sent > count) {
        return {false, "Invalid UDP download totals"};
    }
    const uint32_t received[] = {htonl(downloadRx.unique), htonl(downloadRx.reordered),
                                 htonl(downloadRx.duplicates), htonl(downloadRx.duration)};
    const double rxMbps = logUdp("RX", count, download, downloadRx);
    if (!sendControl(client, received, sizeof(received)) || !readControl(tcp, &ack, 1) || ack != 'V') {
        return {false, "UDP final confirmation missing"};
    }
    const double minimum = speed >= 100 ? minimumFastUdpMbps : 0.0;
    checks::Outcome outcome{uploadRx.unique > 0 && downloadRx.unique > 0 &&
                            txMbps >= minimum && rxMbps >= minimum, {}};
    if (minimum > 0) {
        Serial0.printf("[eth] UDP %s | TX %.1f / RX %.1f Mb/s | min %.0f Mb/s each\r\n",
                       outcome.ok ? "PASS" : "FAIL", txMbps, rxMbps, minimum);
    } else {
        Serial0.printf("[eth] UDP %s | TX %.1f / RX %.1f Mb/s\r\n",
                       outcome.ok ? "PASS" : "FAIL", txMbps, rxMbps);
    }
    snprintf(outcome.detail, sizeof(outcome.detail), "UDP T%.1f R%.1f Mb/s\nUDP lost T%u R%u",
             txMbps, rxMbps, static_cast<unsigned>(count - uploadRx.unique),
             static_cast<unsigned>(count - downloadRx.unique));
    return outcome;
}
}
