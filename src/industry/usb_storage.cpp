#include "industry.h"

#include <EspUsbHost.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

namespace industry {
namespace {
constexpr char mountPath[] = "/usbtest";
constexpr size_t fileSize = 1024 * 1024;
constexpr size_t blockSize = 8192;
constexpr uint32_t detectTimeoutMs = 15000;
EspUsbHost host;
bool started = false;

struct TransferResult {
    size_t written = 0;
    size_t read = 0;
    int64_t writeUs = 0;
    int64_t readUs = 0;
    const char *failure = nullptr;
    int errorNumber = 0;
};

unsigned rate(size_t bytes, int64_t us) {
    return us > 0 ? static_cast<unsigned>(bytes * 1000000ULL / (1024 * us)) : 0;
}

void stage(const char *message) {
    Serial0.printf("[USB MSC] %s\r\n", message);
    progress(message);
}

void fillPattern(uint8_t *data, uint32_t seed, size_t offset) {
    // Give each block a distinct pattern so repeated/misordered blocks fail too.
    uint32_t value = (seed ^ static_cast<uint32_t>(offset)) | 1;
    for (size_t i = 0; i < blockSize; ++i) {
        value ^= value << 13;
        value ^= value >> 17;
        value ^= value << 5;
        data[i] = static_cast<uint8_t>(value);
    }
}

TransferResult exerciseFile() {
    static uint8_t expected[blockSize];
    static uint8_t actual[blockSize];
    TransferResult result;
    const uint32_t seed = esp_random();
    char path[sizeof(mountPath) + 13];
    snprintf(path, sizeof(path), "%s/NM%06lX.TMP", mountPath,
             static_cast<unsigned long>(seed & 0xffffff));
    const auto fail = [&](const char *message, int errorNumber = 0) {
        if (!result.failure) {
            result.failure = message;
            result.errorNumber = errorNumber;
        }
    };

    stage("Writing 1 MiB test file...");
    int64_t ioStarted = esp_timer_get_time();
    int file = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (file < 0) {
        fail("Create file failed", errno);
        return result;
    }
    for (size_t offset = 0; offset < fileSize; offset += blockSize) {
        fillPattern(expected, seed, offset);
        const ssize_t written = write(file, expected, blockSize);
        if (written > 0) result.written += written;
        if (written != blockSize) {
            fail("File write failed", written < 0 ? errno : ENOSPC);
            break;
        }
        delay(1);
    }
    if (!result.failure && fsync(file) != 0) fail("File sync failed", errno);
    if (close(file) != 0) fail("Write close failed", errno);
    result.writeUs = esp_timer_get_time() - ioStarted;

    if (!result.failure) {
        stage("Reading and verifying 1 MiB...");
        ioStarted = esp_timer_get_time();
        file = open(path, O_RDONLY);
        if (file < 0) {
            fail("Open for read failed", errno);
        } else {
            for (size_t offset = 0; offset < fileSize; offset += blockSize) {
                const ssize_t received = read(file, actual, blockSize);
                if (received > 0) result.read += received;
                if (received != blockSize) {
                    fail("Short or failed read", received < 0 ? errno : 0);
                    break;
                }
                fillPattern(expected, seed, offset);
                if (memcmp(expected, actual, blockSize) != 0) {
                    fail("Data mismatch");
                    Serial0.printf("[USB MSC] Mismatch in block at byte %u\r\n", static_cast<unsigned>(offset));
                    break;
                }
                delay(1);
            }
            if (!result.failure) {
                uint8_t extra;
                const ssize_t trailing = read(file, &extra, 1);
                if (trailing != 0) fail("File length check failed", trailing < 0 ? errno : 0);
            }
            if (close(file) != 0) fail("Read close failed", errno);
        }
        result.readUs = esp_timer_get_time() - ioStarted;
    }
    if (unlink(path) != 0) {
        const int errorNumber = errno;
        Serial0.printf("[USB MSC] Could not delete test file %s (errno %d)\r\n", path, errorNumber);
        fail("Cleanup failed", errorNumber);
    }
    return result;
}
}

checks::Outcome usb() {
    if (!started) {
        if (!host.begin()) {
            checks::Outcome result{false, {}};
            snprintf(result.detail, sizeof(result.detail), "USB startup: %s", host.lastErrorName());
            return result;
        }
        started = true;
    }

    stage("Insert one High-Speed FAT32 USB drive (15 s).");
    EspUsbHostDeviceInfo devices[2];
    bool detected = false;
    const uint32_t detectStarted = millis();
    while (millis() - detectStarted < detectTimeoutMs) {
        const size_t count = host.getDevices(devices, 2);
        if (count > 1 || (count == 1 && devices[0].isHub)) {
            return {false, "Connect one USB drive directly to USB-A"};
        }
        if (count == 1) {
            detected = true;
            if (host.mscReady(devices[0].address)) break;
        } else {
            detected = false;
        }
        delay(25);
    }

    if (!detected) return {false, "No USB device detected"};
    const auto &device = devices[0];
    const bool highSpeed = device.speed == USB_SPEED_HIGH;
    const char *speed = highSpeed ? "480M" : device.speed == USB_SPEED_FULL ? "12M" : "1.5M";
    checks::Outcome outcome{false, {}};
    Serial0.printf("[USB MSC] Detected %04X:%04X, %sbit/s, config %u\r\n",
                   device.vid, device.pid, speed, device.configurationValue);
    if (!host.mscReady(device.address)) {
        snprintf(outcome.detail, sizeof(outcome.detail), "USB %04X:%04X %s\nNo MSC storage",
                 device.vid, device.pid, speed);
        return outcome;
    }
    if (!highSpeed) {
        snprintf(outcome.detail, sizeof(outcome.detail), "USB %04X:%04X %s\nNeed High-Speed",
                 device.vid, device.pid, speed);
        return outcome;
    }
    if (host.mscMounted(mountPath) && !host.mscUnmount(mountPath)) {
        return {false, "Previous USB unmount failed. Reconnect the drive."};
    }
    stage("USB drive detected. Mounting FAT...");
    if (!host.mscMount(mountPath, device.address, 0, 1, 2500)) {
        snprintf(outcome.detail, sizeof(outcome.detail), "USB %04X:%04X %s\nFAT mount failed",
                 device.vid, device.pid, speed);
        return outcome;
    }

    const auto result = exerciseFile();
    const bool unmounted = host.mscUnmount(mountPath);
    const unsigned writeRate = rate(result.written, result.writeUs);
    const unsigned readRate = rate(result.read, result.readUs);
    Serial0.printf("[USB MSC] Write %u B in %lld us (%u KiB/s)\r\n"
                   "[USB MSC] Read  %u B in %lld us (%u KiB/s)\r\n",
                   static_cast<unsigned>(result.written), static_cast<long long>(result.writeUs), writeRate,
                   static_cast<unsigned>(result.read), static_cast<long long>(result.readUs), readRate);
    if (result.failure) Serial0.printf("[USB MSC] %s (errno %d)\r\n", result.failure, result.errorNumber);
    if (!unmounted) Serial0.println("[USB MSC] Unmount failed");
    outcome.ok = !result.failure && unmounted;
    const char *status = result.failure ? result.failure : unmounted ? "Data verified" : "Unmount failed";
    snprintf(outcome.detail, sizeof(outcome.detail),
             "USB %04X:%04X %s\nW %u KiB %u KiB/s\nR %u KiB %u KiB/s\n%s",
             device.vid, device.pid, speed, static_cast<unsigned>(result.written / 1024), writeRate,
             static_cast<unsigned>(result.read / 1024), readRate, status);
    return outcome;
}
}
