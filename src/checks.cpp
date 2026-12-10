#include "checks.h"
#include "board.h"

#include <SD_MMC.h>
#include <Wire.h>
#include <driver/i2s_std.h>
#include <driver/sdmmc_host.h>
#include <esp_heap_caps.h>
#include <sdmmc_cmd.h>

namespace {
constexpr char sdPath[] = "/NM_S31.TXT";
constexpr char sdFixture[] =
    "NM-CYD-S31 SDMMC 4BIT\n"
    "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ\n"
    "abcdefghijklmnopqrstuvwxyz !#$%&()*+,-./\n";

uint8_t ahtCrc(const uint8_t *data, size_t length) {
    uint8_t crc = 0xff;
    for (size_t index = 0; index < length; ++index) {
        crc ^= data[index];
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 0x80) ? (crc << 1) ^ 0x31 : crc << 1;
        }
    }
    return crc;
}

bool waitAhtReady(uint8_t &status) {
    const uint32_t started = millis();
    do {
        if (!board::read(board::aht20, &status, 1)) return false;
        if ((status & 0x80) == 0) return true;
        delay(10);
    } while (millis() - started < 150);
    return false;
}

bool logSdSector(sdmmc_card_t &card, uint32_t lba, uint8_t *sector) {
    const esp_err_t result = sdmmc_read_sectors(&card, sector, lba, 1);
    if (result != ESP_OK) {
        Serial0.printf("[SD] LBA %lu read: %s\r\n", static_cast<unsigned long>(lba), esp_err_to_name(result));
        return false;
    }
    Serial0.printf("[SD] LBA %lu read OK, boot signature %02X%02X\r\n",
                   static_cast<unsigned long>(lba), sector[510], sector[511]);
    if (memcmp(sector + 3, "EXFAT   ", 8) == 0) {
        Serial0.println("[SD] exFAT detected. Use a FAT32 fixture card.");
    } else if (memcmp(sector + 3, "NTFS    ", 8) == 0) {
        Serial0.println("[SD] NTFS detected. Use a FAT32 fixture card.");
    } else if (memcmp(sector + 82, "FAT32   ", 8) == 0) {
        Serial0.println("[SD] FAT32 boot sector label found.");
    }
    return true;
}

bool diagnoseSdMount(int frequency) {
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.flags = SDMMC_HOST_FLAG_1BIT | SDMMC_HOST_FLAG_DEINIT_ARG;
    host.max_freq_khz = frequency;
    sdmmc_slot_config_t slot = {};
    slot.cd = SDMMC_SLOT_NO_CD;
    slot.wp = SDMMC_SLOT_NO_WP;
    slot.width = 1;
    slot.flags = SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
    esp_err_t result = sdmmc_host_init();
    if (result != ESP_OK) {
        Serial0.printf("[SD] Raw probe host: %s\r\n", esp_err_to_name(result));
        return false;
    }
    result = sdmmc_host_init_slot(host.slot, &slot);
    const bool slotReady = result == ESP_OK;
    sdmmc_card_t card = {};
    if (slotReady) result = sdmmc_card_init(&host, &card);
    Serial0.printf("[SD] Raw 1-bit %d kHz %s: %s\r\n",
                   frequency, slotReady ? "card init" : "slot init", esp_err_to_name(result));
    bool readOk = false;
    if (result == ESP_OK && card.csd.sector_size == 512) {
        alignas(64) uint8_t sector[512] = {};
        readOk = logSdSector(card, 0, sector);
        const bool volumeBootSector = (sector[0] == 0xeb || sector[0] == 0xe9) &&
            (sector[12] == 2 || memcmp(sector + 3, "EXFAT   ", 8) == 0);
        if (readOk && sector[510] == 0x55 && sector[511] == 0xaa && !volumeBootSector) {
            for (int entry = 446; entry < 510; entry += 16) {
                const uint32_t start = uint32_t(sector[entry + 8]) | (uint32_t(sector[entry + 9]) << 8) |
                                       (uint32_t(sector[entry + 10]) << 16) | (uint32_t(sector[entry + 11]) << 24);
                if (sector[entry + 4] == 0 || start == 0 || start >= card.csd.capacity) continue;
                Serial0.printf("[SD] First MBR partition type 0x%02X\r\n", sector[entry + 4]);
                const bool protectiveMbr = sector[entry + 4] == 0xee;
                readOk = logSdSector(card, start, sector);
                if (readOk && protectiveMbr && memcmp(sector, "EFI PART", 8) == 0) {
                    Serial0.println("[SD] GPT detected. Use an MBR-partitioned FAT32 fixture card.");
                }
                break;
            }
        }
    }
    result = slotReady ? sdmmc_host_deinit_slot(host.slot) : sdmmc_host_deinit();
    if (result != ESP_OK) Serial0.printf("[SD] Raw probe cleanup: %s\r\n", esp_err_to_name(result));
    return readOk;
}

constexpr int sampleRate = 48000;
constexpr size_t audioBlockFrames = 240;
constexpr size_t audioSlots = 2;
constexpr size_t audioBlockSamples = audioBlockFrames * audioSlots;
constexpr size_t audioBlockBytes = audioBlockSamples * sizeof(int16_t);
constexpr unsigned toneBlocks = 70;
constexpr unsigned gapBlocks = 20;
constexpr unsigned leadBlocks = 20;
constexpr unsigned tailBlocks = 30;
constexpr unsigned playbackBlocks = leadBlocks + 2 * toneBlocks + gapBlocks + tailBlocks;
constexpr unsigned microphoneBlocks = 400;  // 2 seconds at 240 frames per 5 ms block.
constexpr uint8_t codecAudio[][2] = {
    {0x00, 0x1f}, {0x00, 0x00}, {0x44, 0x08}, {0x01, 0x30},
    {0x02, 0x00}, {0x03, 0x10}, {0x04, 0x10}, {0x05, 0x00},
    {0x0b, 0x00}, {0x0c, 0x00}, {0x10, 0x1f}, {0x11, 0x7f},
    {0x00, 0x80}, {0x01, 0x3f}, {0x07, 0x00}, {0x08, 0xff},
    {0x06, 0x03}, {0x09, 0x0c}, {0x0a, 0x0c}, {0x13, 0x10},
    {0x1b, 0x0a}, {0x1c, 0x6a}, {0x44, 0x08}, {0x0e, 0x02},
    {0x12, 0x00}, {0x0d, 0x01}, {0x14, 0x1a}, {0x15, 0x40},
    {0x16, 0x02}, {0x17, 0xbf}, {0x37, 0x08}, {0x45, 0x00},
    {0x32, 0xbf}, {0x31, 0x00},
};
constexpr uint8_t codecSleep[][2] = {
    {0x31, 0x20}, {0x32, 0x00}, {0x0e, 0xff}, {0x12, 0x02},
    {0x14, 0x00}, {0x0d, 0xfa}, {0x15, 0x00}, {0x45, 0x01},
};

bool transferAudio(i2s_chan_handle_t channel, int16_t *samples, bool capture) {
    size_t transferred = 0;
    const esp_err_t status = capture ? i2s_channel_read(channel, samples, audioBlockBytes, &transferred, 150)
                                    : i2s_channel_write(channel, samples, audioBlockBytes, &transferred, 150);
    if (status == ESP_OK && transferred == audioBlockBytes) return true;
    Serial0.printf("[AUDIO] I2S %s: %s, %u/%u bytes\r\n", capture ? "RX" : "TX", esp_err_to_name(status),
                   unsigned(transferred), unsigned(audioBlockBytes));
    return false;
}

void makeTestAudio(unsigned block, int16_t *stereo) {
    const int first = int(block) - int(leadBlocks);
    const int second = first - int(toneBlocks + gapBlocks);
    const bool firstTone = first >= 0 && first < int(toneBlocks);
    const bool secondTone = second >= 0 && second < int(toneBlocks);
    if (!firstTone && !secondTone) {
        memset(stereo, 0, audioBlockBytes);
        return;
    }
    const int offset = (firstTone ? first : second) * audioBlockFrames;
    const float radiansPerSample = 6.283185307f * (firstTone ? 600 : 1200) / sampleRate;
    constexpr int toneFrames = toneBlocks * audioBlockFrames;
    for (int frame = 0; frame < int(audioBlockFrames); ++frame) {
        const int position = offset + frame;
        const int ramp = min(240, min(position, toneFrames - 1 - position));
        const int16_t sample = 9000 * (ramp / 240.0f) * sinf(position * radiansPerSample);
        stereo[2 * frame] = stereo[2 * frame + 1] = sample;
    }
}

int findMicSlot(const int16_t *recording) {
    constexpr size_t frames = microphoneBlocks * audioBlockFrames;
    double energy[audioSlots] = {};
    int32_t peak[audioSlots] = {};
    for (size_t slot = 0; slot < audioSlots; ++slot) {
        int64_t sum = 0;
        uint64_t squares = 0;
        for (size_t frame = 0; frame < frames; ++frame) {
            const int32_t sample = recording[frame * audioSlots + slot];
            sum += sample;
            squares += sample * sample;
            peak[slot] = max(peak[slot], abs(sample));
        }
        const double mean = double(sum) / frames;
        energy[slot] = double(squares) / frames - mean * mean;
    }
    Serial0.printf("[AUDIO] Captured %u ms | mic AC RMS left=%.1f right=%.1f, peak left=%ld right=%ld\r\n",
                   unsigned(frames * 1000 / sampleRate), sqrt(max(0.0, energy[0])),
                   sqrt(max(0.0, energy[1])), static_cast<long>(peak[0]), static_cast<long>(peak[1]));
    const int slot = energy[1] > energy[0] ? 1 : 0;
    return energy[slot] >= 64.0 ? slot : -1;
}
}

namespace checks {
Outcome battery() {
    uint8_t previous;
    if (!board::read(board::expander, 0x01, &previous, 1)) return {false, "Cannot read EXIO4 output state"};
    const bool enabled = board::configureOutputs(board::batteryEnable, board::batteryEnable);
    int32_t sum = 0;
    int32_t lowest = INT32_MAX;
    int32_t highest = INT32_MIN;
    constexpr unsigned samples = 8;
    if (enabled) {
        Serial0.println("[BAT] EXIO4 on. Sampling GPIO43.");
        delay(5);
        for (unsigned sample = 0; sample < samples; ++sample) {
            const int32_t mv = analogReadMilliVolts(board::batteryAdc);
            sum += mv;
            lowest = min(lowest, mv);
            highest = max(highest, mv);
        }
    }
    if (!board::setOutputs(board::batteryEnable, previous)) return {false, "Cannot restore EXIO4"};
    if (!enabled) return {false, "Cannot enable EXIO4"};
    constexpr int dividerGain = 2;
    const int millivolts = (dividerGain * sum + int(samples / 2)) / int(samples);
    Serial0.printf("[BAT] GPIO43 avg=%ld mV min=%ld max=%ld, nominal divider gain=%d\r\n",
                   static_cast<long>(sum / int(samples)), static_cast<long>(lowest),
                   static_cast<long>(highest), dividerGain);
    if (lowest <= 0) return {false, "GPIO43 returned a non-positive ADC sample"};
    const int percent = constrain((millivolts - 3300) / 9, 0, 100);
    Outcome result = {millivolts >= board::batteryMinMv && millivolts <= board::batteryMaxMv, {}};
    if (result.ok) {
        snprintf(result.detail, sizeof(result.detail), "BAT %d mV, approx. %d%%", millivolts, percent);
    } else {
        snprintf(result.detail, sizeof(result.detail), "BAT %d mV, expected %d-%d mV",
                 millivolts, board::batteryMinMv, board::batteryMaxMv);
    }
    return result;
}

Outcome sdCard() {
    if (!SD_MMC.setPins(24, 25, 20, 21, 22, 23)) return {false, "SDMMC slot 0 pin setup failed"};
    Serial0.println("[SD] Mounting FAT at 20 MHz in 4-bit mode");
    if (!SD_MMC.begin("/sdcard", false, false, SDMMC_FREQ_DEFAULT)) {
        Serial0.println("[SD] 4-bit failed. Checking 1-bit at the same clock.");
        if (!SD_MMC.begin("/sdcard", true, false, SDMMC_FREQ_DEFAULT)) {
            if (!diagnoseSdMount(SDMMC_FREQ_DEFAULT)) diagnoseSdMount(400);
            return {false, "4-bit and 1-bit mount failed. See raw sector diagnostics."};
        }
        SD_MMC.end();
        return {false, "1-bit mount OK; 4-bit failed. Check DAT1-DAT3 and contacts."};
    }
    Serial0.println("[SD] 4-bit mount OK. Reading /NM_S31.TXT.");
    Outcome result = {false, "Fixture /NM_S31.TXT missing"};
    File file = SD_MMC.open(sdPath, FILE_READ);
    if (file && !file.isDirectory()) {
        constexpr size_t fixtureBytes = sizeof(sdFixture) - 1;
        constexpr size_t maxFixtureBytes = fixtureBytes + 3 + 3;
        uint8_t bytes[maxFixtureBytes + 1] = {};
        const size_t size = file.size();
        const size_t read = file.read(bytes, sizeof(bytes));
        Serial0.printf("[SD] Fixture size=%u, read=%u, first bytes:", unsigned(size), unsigned(read));
        for (size_t index = 0; index < min(read, size_t(8)); ++index) Serial0.printf(" %02X", bytes[index]);
        Serial0.println();
        const uint8_t bom[] = {0xef, 0xbb, 0xbf};
        size_t offset = read >= sizeof(bom) && memcmp(bytes, bom, sizeof(bom)) == 0 ? sizeof(bom) : 0;
        if (offset) Serial0.println("[SD] UTF-8 BOM found.");
        size_t matched = 0;
        while (offset < read && matched < fixtureBytes) {
            if (bytes[offset] == '\r' && sdFixture[matched] == '\n') ++offset;
            if (offset >= read || bytes[offset] != uint8_t(sdFixture[matched])) break;
            ++offset;
            ++matched;
        }
        if (size == 0 && read == 0) {
            result = {false, "NM_S31.TXT is empty. Copy the fixture file to the card."};
        } else if (read < min(size, sizeof(bytes))) {
            snprintf(result.detail, sizeof(result.detail), "Fixture read incomplete: %u/%u bytes",
                     unsigned(read), unsigned(min(size, sizeof(bytes))));
        } else if (matched == fixtureBytes && offset == read && read <= maxFixtureBytes && size <= read) {
            result.ok = true;
            snprintf(result.detail, sizeof(result.detail), "Fixture matched, card %llu MiB",
                     static_cast<unsigned long long>(SD_MMC.cardSize() / (1024 * 1024)));
        } else {
            snprintf(result.detail, sizeof(result.detail), "Fixture content mismatch at file byte %u; see SD log",
                     unsigned(offset));
        }
    }
    file.close();
    SD_MMC.end();
    return result;
}

Outcome aht20() {
    constexpr uint32_t sampleGapMs = 300;
    constexpr int samples = 3;
    constexpr uint8_t reset = 0xba;
    if (!board::write(board::aht20, &reset, 1)) return {false, "AHT20 soft reset 0xBA failed"};
    delay(20);
    uint8_t status;
    if (!waitAhtReady(status)) return {false, "AHT20 not ready after soft reset"};
    Serial0.printf("[AHT20] Address 0x%02X ACK; soft reset 0xBA status=0x%02X, sample gap=%lu ms\r\n",
                   board::aht20, status, static_cast<unsigned long>(sampleGapMs));
    // Reinitialize even when the calibration bit is already set. This rules out a
    // stale status register when temperature works but the humidity field stays zero.
    const uint8_t initialize[] = {0xbe, 0x08, 0x00};
    if (!board::write(board::aht20, initialize, sizeof(initialize))) return {false, "AHT20 init 0xBE failed"};
    delay(20);
    if (!waitAhtReady(status) || (status & 0x08) == 0) return {false, "AHT20 calibration not ready after init"};
    Serial0.printf("[AHT20] Forced init 0xBE 08 00, status=0x%02X\r\n", status);
    float temperatureSum = 0;
    float humiditySum = 0;
    Outcome result = {true, {}};
    const uint32_t samplingStarted = millis();
    for (int sample = 0; sample < samples; ++sample) {
        if (sample > 0) delay(sampleGapMs);
        const uint8_t trigger[] = {0xac, 0x33, 0x00};
        if (!board::write(board::aht20, trigger, sizeof(trigger))) return {false, "AHT20 trigger failed"};
        delay(85);
        if (!waitAhtReady(status)) return {false, "AHT20 measurement not ready"};
        uint8_t data[7];
        if (!board::read(board::aht20, data, sizeof(data))) return {false, "AHT20 short read"};
        const uint8_t expectedCrc = ahtCrc(data, 6);
        Serial0.printf("[AHT20] %d/%d +%lu ms frame=%02X %02X %02X %02X %02X %02X %02X CRC expected=0x%02X\r\n",
                       sample + 1, samples, static_cast<unsigned long>(millis() - samplingStarted),
                       data[0], data[1], data[2], data[3], data[4], data[5], data[6], expectedCrc);
        if (data[0] & 0x80) return {false, "AHT20 frame still busy"};
        if ((data[0] & 0x08) == 0) return {false, "AHT20 calibration bit is clear"};
        if (expectedCrc != data[6]) return {false, "AHT20 measurement CRC mismatch"};
        const uint32_t humidityRaw = (uint32_t(data[1]) << 12) | (uint32_t(data[2]) << 4) | (data[3] >> 4);
        const uint32_t temperatureRaw = (uint32_t(data[3] & 0x0f) << 16) | (uint32_t(data[4]) << 8) | data[5];
        const float temperature = temperatureRaw * (200.0f / 1048576) - 50;
        const float humidity = humidityRaw * (100.0f / 1048576);
        Serial0.printf("[AHT20] humidityRaw=%05lX temperatureRaw=%05lX | %.3f %%RH / %.2f C\r\n",
                       static_cast<unsigned long>(humidityRaw), static_cast<unsigned long>(temperatureRaw),
                       humidity, temperature);
        if (result.ok && humidityRaw == 0) {
            result.ok = false;
            snprintf(result.detail, sizeof(result.detail), "AHT20 humidity raw is zero; check sensor part (%.2f C)", temperature);
        } else if (result.ok && (temperature < -10 || temperature > 60 || humidityRaw == 0xfffff)) {
            result.ok = false;
            snprintf(result.detail, sizeof(result.detail), "Sample %d out of range: %.2f C / %.3f %%RH",
                     sample + 1, temperature, humidity);
        }
        temperatureSum += temperature;
        humiditySum += humidity;
    }
    if (!result.ok) return result;
    snprintf(result.detail, sizeof(result.detail), "%d samples: %.1f C / %.1f %%RH",
             samples, temperatureSum / samples, humiditySum / samples);
    return result;
}

Outcome speaker(AudioWaveformCallback waveform) {
    if (!board::configureOutputs(board::amplifier, 0)) return {false, "Cannot mute amplifier (P1)"};
    Wire.beginTransmission(board::codec);
    const uint8_t probe = Wire.endTransmission();
    if (probe != 0) {
        Wire.beginTransmission(0x19);
        if (Wire.endTransmission() == 0) return {false, "ES8311 0x18 absent; 0x19 ACK. Check CE strap."};
        Serial0.printf("[ES8311] 0x18 probe Wire status %u\r\n", probe);
        return {false, "ES8311 0x18 did not respond. Check power and I2C."};
    }
    uint8_t idHigh, idLow;
    if (!board::read(board::codec, 0xfd, &idHigh, 1) || !board::read(board::codec, 0xfe, &idLow, 1)) {
        return {false, "ES8311 0x18 ACK, but ID registers could not be read"};
    }
    Serial0.printf("[ES8311] 0x18 ID=%02X%02X\r\n", idHigh, idLow);
    if (idHigh != 0x83 || idLow != 0x11) {
        Outcome result = {false, {}};
        snprintf(result.detail, sizeof(result.detail), "ES8311 ID %02X%02X, expected 8311", idHigh, idLow);
        return result;
    }

    i2s_chan_handle_t tx = nullptr;
    i2s_chan_handle_t rx = nullptr;
    i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    channel.dma_frame_num = audioBlockFrames;
    channel.auto_clear = true;
    i2s_std_config_t standard = {};
    standard.clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(sampleRate);
    standard.slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO);
    standard.gpio_cfg.mclk = GPIO_NUM_33;
    standard.gpio_cfg.bclk = GPIO_NUM_34;
    standard.gpio_cfg.ws = GPIO_NUM_35;
    standard.gpio_cfg.dout = GPIO_NUM_36;
    standard.gpio_cfg.din = GPIO_NUM_37;

    auto *recording = static_cast<int16_t *>(
        heap_caps_malloc(microphoneBlocks * audioBlockBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!recording) return {false, "Audio capture buffer unavailable. Check PSRAM."};

    bool txEnabled = false;
    bool rxEnabled = false;
    bool codecTouched = false;
    const char *error = [&]() -> const char * {
        if (i2s_new_channel(&channel, &tx, &rx) != ESP_OK ||
            i2s_channel_init_std_mode(tx, &standard) != ESP_OK ||
            i2s_channel_init_std_mode(rx, &standard) != ESP_OK ||
            i2s_channel_enable(tx) != ESP_OK) return "I2S duplex or MCLK setup failed";
        txEnabled = true;
        codecTouched = true;
        for (const auto &reg : codecAudio) {
            if (!board::write(board::codec, reg, sizeof(reg))) {
                Serial0.printf("[ES8311] Register 0x%02X write failed\r\n", reg[0]);
                return "ES8311 microphone/playback setup failed";
            }
            if (reg[0] == 0x00 && reg[1] == 0x1f) delay(20);
        }
        uint8_t micMode, adcScale, adcVolume, dacVolume, loopback;
        if (!board::read(board::codec, 0x14, &micMode, 1) ||
            !board::read(board::codec, 0x16, &adcScale, 1) ||
            !board::read(board::codec, 0x17, &adcVolume, 1) ||
            !board::read(board::codec, 0x32, &dacVolume, 1) ||
            !board::read(board::codec, 0x44, &loopback, 1)) {
            return "ES8311 microphone configuration readback failed";
        }
        Serial0.printf("[ES8311] reg14=0x%02X analog MIC1 PGA=%u dB, reg16=0x%02X ADC scale=%u dB, reg44=0x%02X\r\n",
                       micMode, unsigned((micMode & 0x0f) * 3), adcScale, unsigned((adcScale & 7) * 6), loopback);
        Serial0.printf("[ES8311] reg17=0x%02X ADC volume=%.1f dB, reg32=0x%02X DAC volume=%.1f dB\r\n",
                       adcVolume, adcVolume * 0.5f - 95.5f, dacVolume, dacVolume * 0.5f - 95.5f);
        if ((micMode & 0x70) != 0x10) return "ES8311 is not in analog MIC1 mode";
        if (loopback != 0x08) return "ES8311 DAC-to-ADC loopback is not disabled";
        if (!board::setOutputs(board::amplifier, board::amplifier)) return "Cannot enable amplifier";
        delay(45);
        int16_t stereo[audioBlockSamples];
        Serial0.println("[AUDIO] Playing 600 Hz and 1200 Hz; microphone recording starts afterwards");
        for (unsigned block = 0; block < playbackBlocks; ++block) {
            makeTestAudio(block, stereo);
            if (!transferAudio(tx, stereo, false)) return "Test tone playback failed";
        }
        delay(200);
        Serial0.printf("[AUDIO] Recording onboard microphone for %u ms: speak or tap the microphone now\r\n",
                       unsigned(microphoneBlocks * audioBlockFrames * 1000 / sampleRate));
        if (i2s_channel_enable(rx) != ESP_OK) return "Cannot start microphone RX";
        rxEnabled = true;
        for (unsigned block = 0; block < microphoneBlocks; ++block) {
            memset(stereo, 0, sizeof(stereo));
            if (!transferAudio(tx, stereo, false)) return "Silent playback during capture failed";
            int16_t *captured = recording + block * audioBlockSamples;
            if (!transferAudio(rx, captured, true)) return "Microphone capture incomplete";
            if (waveform) waveform(captured, audioBlockFrames, block, microphoneBlocks);
        }
        const esp_err_t rxStopped = i2s_channel_disable(rx);
        if (rxStopped != ESP_OK) return "Cannot stop microphone RX";
        rxEnabled = false;
        const int slot = findMicSlot(recording);
        if (slot < 0) return "Microphone capture has no usable signal";
        constexpr int32_t replayGain = 8;
        constexpr int32_t replayLimit = 12000;
        Serial0.printf("[AUDIO] Replaying separate microphone audio with %ldx gain, peak limit %ld\r\n",
                       static_cast<long>(replayGain), static_cast<long>(replayLimit));
        delay(350);
        for (unsigned block = 0; block < microphoneBlocks; ++block) {
            const int16_t *source = recording + block * audioBlockSamples;
            for (size_t frame = 0; frame < audioBlockFrames; ++frame) {
                const int32_t amplified = int32_t(source[2 * frame + slot]) * replayGain;
                const int16_t replay = amplified > replayLimit ? replayLimit :
                                       amplified < -replayLimit ? -replayLimit : amplified;
                stereo[2 * frame] = stereo[2 * frame + 1] = replay;
            }
            if (!transferAudio(tx, stereo, false)) return "Recorded audio playback failed";
        }
        delay(50);
        return nullptr;
    }();

    const bool muted = board::setOutputs(board::amplifier, 0);
    bool codecStopped = true;
    if (codecTouched) {
        for (const auto &reg : codecSleep) {
            if (!board::write(board::codec, reg, sizeof(reg))) codecStopped = false;
        }
    }
    bool i2sStopped = true;
    if (rxEnabled && i2s_channel_disable(rx) != ESP_OK) i2sStopped = false;
    if (txEnabled && i2s_channel_disable(tx) != ESP_OK) i2sStopped = false;
    if (rx && i2s_del_channel(rx) != ESP_OK) i2sStopped = false;
    if (tx && i2s_del_channel(tx) != ESP_OK) i2sStopped = false;
    heap_caps_free(recording);
    if (!muted || !codecStopped || !i2sStopped) {
        if (error) Serial0.printf("[AUDIO] Before shutdown: %s\r\n", error);
        return {false, "Audio shutdown failed"};
    }
    if (error) {
        Outcome result = {false, {}};
        snprintf(result.detail, sizeof(result.detail), "%s", error);
        return result;
    }
    return {true, "Confirm tones and your voice in the microphone replay"};
}

Outcome buzzer() {
    if (!board::configureOutputs(board::buzzer, 0)) return {false, "TCA9554 P5 setup failed"};
    Serial0.println("[BUZZER] EXIO5 active-high: two 650 ms beeps; loudness is set by the buzzer hardware");
    for (int pulse = 0; pulse < 2; ++pulse) {
        const bool on = board::setOutputs(board::buzzer, board::buzzer);
        if (on) delay(650);
        if (!board::setOutputs(board::buzzer, 0)) return {false, "Buzzer off failed"};
        if (!on) return {false, "Buzzer on failed"};
        if (pulse == 0) delay(250);
    }
    return {true, "Confirm two 650 ms buzzer beeps"};
}

void ButtonCycle::reset(uint8_t pressed, uint32_t now) {
    candidate_ = stable_ = pressed;
    armed_ = ~pressed & 7;
    down_ = done_ = 0;
    changedAt_ = now;
}

bool ButtonCycle::debounceDue(uint32_t now) const {
    return candidate_ != stable_ && now - changedAt_ >= 30;
}

uint8_t ButtonCycle::update(uint8_t pressed, uint32_t now) {
    if (candidate_ != pressed) {
        candidate_ = pressed;
        changedAt_ = now;
    }
    if (!debounceDue(now)) return done_;
    const uint8_t released = stable_ & ~candidate_;
    const uint8_t pushed = candidate_ & ~stable_;
    done_ |= down_ & released;
    down_ &= ~released;
    armed_ |= released;
    if (candidate_ == 1 || candidate_ == 2 || candidate_ == 4) down_ |= pushed & armed_;
    if (candidate_ & (candidate_ - 1)) down_ = 0;
    stable_ = candidate_;
    return done_;
}
}
