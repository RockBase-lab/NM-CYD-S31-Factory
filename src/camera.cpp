#include "camera.h"
#include "board.h"

#include <driver/i2c_master.h>
#include <esp_cam_sensor_detect.h>
#include <esp_video_device.h>
#include <esp_video_init.h>
#include <esp_video_ioctl.h>
#include <esp_private/esp_cam_dvp.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <ov5640.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <unistd.h>

extern "C" void __real_esp_cam_sensor_detect_get_array(esp_cam_sensor_detect_fn_t **begin,
                                                      esp_cam_sensor_detect_fn_t **end);

extern "C" void __wrap_esp_cam_sensor_detect_get_array(esp_cam_sensor_detect_fn_t **begin,
                                                      esp_cam_sensor_detect_fn_t **end) {
    __real_esp_cam_sensor_detect_get_array(begin, end);
#if CONFIG_CAMERA_SENSOR_MOTOR_DETECT_METHOD_STATIC_STORE && CONFIG_CAMERA_OV5640 && \
    !CONFIG_CAMERA_OV5640_AUTO_DETECT_DVP_INTERFACE_SENSOR
    static esp_cam_sensor_detect_fn_t detectors[32] = {
        {[](void *config) {
            return ov5640_detect(static_cast<esp_cam_sensor_config_t *>(config));
        }, ESP_CAM_SENSOR_DVP, OV5640_SCCB_ADDR},
    };
    const size_t count = *end - *begin;
    if (count >= sizeof(detectors) / sizeof(detectors[0])) return;
    memcpy(detectors + 1, *begin, count * sizeof(detectors[0]));
    *begin = detectors;
    *end = detectors + count + 1;
#endif
}

namespace {
constexpr unsigned bufferCount = 2;
constexpr uint32_t captureType = V4L2_BUF_TYPE_VIDEO_CAPTURE;
constexpr uint8_t controls = board::cameraPwdn | board::cameraReset;
struct Mapping {
    uint8_t *data = nullptr;
    size_t length = 0;
};
Mapping buffers[bufferCount];
bool initialized = false;
bool streaming = false;
bool controlsTouched = false;
int device = -1;
v4l2_pix_format format;

v4l2_buffer buffer(unsigned index = 0) {
    v4l2_buffer value = {};
    value.type = captureType;
    value.memory = V4L2_MEMORY_MMAP;
    value.index = index;
    return value;
}

checks::Outcome failure(const char *message) {
    const int error = errno;
    const bool stopped = camera::stop();
    checks::Outcome result = {false, {}};
    snprintf(result.detail, sizeof(result.detail), "%s%s", message, stopped ? "" : " / cleanup failed");
    Serial0.printf("[DVP] %s (errno %d)\n", result.detail, error);
    return result;
}

void diagnoseSensor(i2c_master_bus_handle_t bus, gpio_num_t pin, uint32_t frequency) {
    constexpr int controller = 0;
    const esp_err_t clock = esp_cam_ctlr_dvp_start_clock(controller, pin, CAM_CLK_SRC_DEFAULT, frequency);
    if (clock != ESP_OK) {
        Serial0.printf("[DVP] Diagnostic XCLK start failed: %s\r\n", esp_err_to_name(clock));
        return;
    }
    delay(30);
    constexpr uint8_t addresses[] = {0x20, 0x21, 0x30, 0x38, 0x3c, 0x48, 0x68, 0x6e};
    for (uint8_t address : addresses) {
        const esp_err_t response = i2c_master_probe(bus, address, 15);
        Serial0.printf("[DVP] SCCB 0x%02X: %s\r\n", address,
                       response == ESP_OK ? "ACK" : esp_err_to_name(response));
        if (address != 0x3c || response != ESP_OK) continue;

        i2c_device_config_t config = {};
        config.dev_addr_length = I2C_ADDR_BIT_LEN_7;
        config.device_address = address;
        config.scl_speed_hz = board::i2cSpeed;
        i2c_master_dev_handle_t sensor;
        const esp_err_t addResult = i2c_master_bus_add_device(bus, &config, &sensor);
        if (addResult != ESP_OK) {
            Serial0.printf("[DVP] SCCB 0x3C device setup: %s\r\n", esp_err_to_name(addResult));
            continue;
        }
        const uint8_t reg[] = {0x30, 0x0a};
        uint8_t id[2];
        const esp_err_t idResult = i2c_master_transmit_receive(sensor, reg, sizeof(reg), id, sizeof(id), 30);
        if (idResult == ESP_OK) {
            Serial0.printf("[DVP] SCCB 0x3C ID=%02X%02X at register 0x300A\r\n", id[0], id[1]);
            if (id[0] == 0x56 && id[1] == 0x40) {
                Serial0.println("[DVP] OV5640 responds; check sensor initialization and capture setup.");
            }
        } else {
            Serial0.printf("[DVP] SCCB 0x3C ID read: %s\r\n", esp_err_to_name(idResult));
        }
        const esp_err_t removed = i2c_master_bus_rm_device(sensor);
        if (removed != ESP_OK) Serial0.printf("[DVP] SCCB device cleanup: %s\r\n", esp_err_to_name(removed));
    }
    const esp_err_t stopped = esp_cam_ctlr_dvp_deinit(controller);
    if (stopped != ESP_OK) Serial0.printf("[DVP] Diagnostic XCLK stop: %s\r\n", esp_err_to_name(stopped));
}

uint16_t toRgb565(int luma, int chromaU, int chromaV) {
    const int luminance = max(0, luma - 16);
    const int blueShift = chromaU - 128;
    const int redShift = chromaV - 128;
    const int red = constrain((298 * luminance + 409 * redShift + 128) >> 8, 0, 255);
    const int green = constrain((298 * luminance - 100 * blueShift - 208 * redShift + 128) >> 8, 0, 255);
    const int blue = constrain((298 * luminance + 516 * blueShift + 128) >> 8, 0, 255);
    return ((red >> 3) << 11) | ((green >> 2) << 5) | (blue >> 3);
}
}

namespace camera {
checks::Outcome start() {
    if (!stop()) return {false, "Previous DVP session failed to close; reboot"};
    if (board::cameraUsesExio) {
        controlsTouched = true;
        if (!board::configureOutputs(controls, board::cameraPwdn) || !board::setOutputs(controls, 0)) {
            return failure("TCA9554 camera control failed");
        }
        delay(15);
        if (!board::setOutputs(controls, board::cameraReset)) return failure("Camera reset release failed");
        delay(30);
        uint8_t levels;
        if (!board::read(board::expander, 0x00, &levels, 1)) return failure("Camera EXIO readback failed");
        Serial0.printf("[DVP] EXIO P2 PWDN=%u P3 RESET=%u\r\n",
                       unsigned(bool(levels & board::cameraPwdn)),
                       unsigned(bool(levels & board::cameraReset)));
        if ((levels & controls) != board::cameraReset) return failure("Camera EXIO levels do not match setup");
    }

    i2c_master_bus_handle_t sharedBus;
    if (i2c_master_get_bus_handle(I2C_NUM_0, &sharedBus) != ESP_OK) return failure("Shared SCCB bus unavailable");
    esp_video_init_dvp_config_t dvp = {};
    dvp.sccb_config.init_sccb = false;
    dvp.sccb_config.i2c_handle = sharedBus;
    dvp.sccb_config.freq = board::i2cSpeed;
    dvp.reset_pin = GPIO_NUM_NC;
    dvp.pwdn_pin = GPIO_NUM_NC;
    dvp.dvp_pin.data_width = CAM_CTLR_DATA_WIDTH_8;
    for (int bit = 0; bit < 8; ++bit) dvp.dvp_pin.data_io[bit] = static_cast<gpio_num_t>(46 + bit);
    dvp.dvp_pin.pclk_io = GPIO_NUM_54;
    dvp.dvp_pin.xclk_io = GPIO_NUM_55;
    dvp.dvp_pin.vsync_io = GPIO_NUM_56;
    dvp.dvp_pin.de_io = GPIO_NUM_57;
    dvp.xclk_freq = 20000000;
    esp_video_init_config_t config = {};
    config.dvp = &dvp;
    Serial0.printf("[DVP] Sensor probe SCCB GPIO0/1, XCLK GPIO55 at %lu Hz\r\n",
                   static_cast<unsigned long>(dvp.xclk_freq));
    const esp_err_t initResult = esp_video_init_with_flags(&config, ESP_VIDEO_INIT_FLAGS_DVP);
    if (initResult != ESP_OK) {
        Serial0.printf("[DVP] Init: %s\n", esp_err_to_name(initResult));
        return failure("DVP init failed. Check camera and FPC.");
    }
    initialized = true;
    device = open(ESP_VIDEO_DVP_DEVICE_NAME, O_RDWR);
    if (device < 0) {
        if (errno == ENOENT) {
            if (esp_video_deinit_with_flags(ESP_VIDEO_INIT_FLAGS_DVP) == ESP_OK) {
                initialized = false;
                diagnoseSensor(sharedBus, dvp.dvp_pin.xclk_io, dvp.xclk_freq);
            }
            errno = ENOENT;
            return failure("DVP device not registered. See SCCB diagnostics.");
        }
        return failure("Cannot open DVP capture");
    }

    v4l2_format image = {};
    image.type = captureType;
    if (ioctl(device, VIDIOC_G_FMT, &image) != 0 || ioctl(device, VIDIOC_S_FMT, &image) != 0) {
        return failure("Cannot configure DVP format");
    }
    format = image.fmt.pix;
    const bool supported = format.pixelformat == V4L2_PIX_FMT_RGB565 ||
                           format.pixelformat == V4L2_PIX_FMT_RGB565X ||
                           format.pixelformat == V4L2_PIX_FMT_YUYV ||
                           format.pixelformat == V4L2_PIX_FMT_UYVY;
    if (!supported || !format.height || !format.width || (format.width & 1)) {
        return failure("DVP requires RGB565 or packed YUV422");
    }
    if (format.bytesperline == 0) format.bytesperline = format.width * 2;
    if (format.bytesperline < format.width * 2) return failure("Invalid DVP frame stride");

    timeval timeout = {};
    timeout.tv_usec = 120000;
    if (ioctl(device, VIDIOC_S_DQBUF_TIMEOUT, &timeout) != 0) return failure("Cannot set DVP frame timeout");
    v4l2_requestbuffers request = {};
    request.count = bufferCount;
    request.type = captureType;
    request.memory = V4L2_MEMORY_MMAP;
    if (ioctl(device, VIDIOC_REQBUFS, &request) != 0 || request.count < bufferCount) {
        return failure("Cannot allocate DVP buffers");
    }
    for (unsigned index = 0; index < bufferCount; ++index) {
        v4l2_buffer frame = buffer(index);
        if (ioctl(device, VIDIOC_QUERYBUF, &frame) != 0) return failure("Cannot query DVP buffer");
        void *mapping = mmap(nullptr, frame.length, PROT_READ | PROT_WRITE, MAP_SHARED, device, frame.m.offset);
        if (mapping == MAP_FAILED || !mapping) return failure("Cannot map DVP buffer");
        buffers[index] = {static_cast<uint8_t *>(mapping), frame.length};
        if (ioctl(device, VIDIOC_QBUF, &frame) != 0) return failure("Cannot queue DVP buffer");
    }

    int type = captureType;
    if (ioctl(device, VIDIOC_STREAMON, &type) != 0) return failure("Cannot start DVP stream");
    streaming = true;
    checks::Outcome result = {true, {}};
    snprintf(result.detail, sizeof(result.detail), "DVP %lu x %lu",
             static_cast<unsigned long>(format.width), static_cast<unsigned long>(format.height));
    return result;
}

Frame preview(uint16_t *pixels, uint32_t *fingerprint) {
    if (!streaming) return Frame::Error;
    v4l2_buffer frame = buffer();
    if (ioctl(device, VIDIOC_DQBUF, &frame) != 0) return Frame::Waiting;
    const size_t required = size_t(format.height - 1) * format.bytesperline + size_t(format.width) * 2;
    const bool valid = frame.index < bufferCount && required <= frame.bytesused &&
                       frame.bytesused <= buffers[frame.index].length && !(frame.flags & V4L2_BUF_FLAG_ERROR);
    if (valid && fingerprint) {
        const auto *data = buffers[frame.index].data;
        uint32_t hash = 2166136261U;
        for (size_t offset = 0; offset < required; offset += 257) {
            hash = (hash ^ data[offset]) * 16777619U;
        }
        *fingerprint = hash;
    }
    if (valid && pixels) {
        const auto *source = buffers[frame.index].data;
        for (int row = 0; row < previewHeight; ++row) {
            // The camera is mounted opposite to the LCD orientation: rotate 180 degrees
            // by sampling both source axes in reverse, without changing the raw stream.
            const int sourceRow = previewHeight - 1 - row;
            const auto *line = source + (sourceRow * format.height / previewHeight) * format.bytesperline;
            for (int column = 0; column < previewWidth; ++column) {
                const unsigned pixel = (previewWidth - 1 - column) * format.width / previewWidth;
                const auto *pair = line + (pixel & ~1U) * 2;
                uint16_t rgb;
                if (format.pixelformat == V4L2_PIX_FMT_YUYV) {
                    rgb = toRgb565(pair[(pixel & 1) * 2], pair[1], pair[3]);
                } else if (format.pixelformat == V4L2_PIX_FMT_UYVY) {
                    rgb = toRgb565(pair[(pixel & 1) * 2 + 1], pair[0], pair[2]);
                } else {
                    const auto *sample = line + pixel * 2;
                    rgb = format.pixelformat == V4L2_PIX_FMT_RGB565 ?
                          (sample[1] << 8) | sample[0] : (sample[0] << 8) | sample[1];
                }
                pixels[row * previewWidth + column] = rgb;
            }
        }
    }
    if (ioctl(device, VIDIOC_QBUF, &frame) != 0) return Frame::Error;
    return valid ? Frame::Ready : Frame::Waiting;
}

bool stop() {
    bool ok = true;
    if (device >= 0) {
        int type = captureType;
        if (streaming && ioctl(device, VIDIOC_STREAMOFF, &type) != 0) ok = false;
        streaming = false;
        for (auto &mapping : buffers) {
            if (mapping.data && munmap(mapping.data, mapping.length) != 0) ok = false;
            mapping = {};
        }
        if (close(device) != 0) ok = false;
        device = -1;
    }
    if (initialized) {
        if (esp_video_deinit_with_flags(ESP_VIDEO_INIT_FLAGS_DVP) == ESP_OK) initialized = false;
        else return false;
    }
    if (controlsTouched) {
        if (board::setOutputs(controls, board::cameraPwdn)) controlsTouched = false;
        else ok = false;
    }
    return ok;
}
}
