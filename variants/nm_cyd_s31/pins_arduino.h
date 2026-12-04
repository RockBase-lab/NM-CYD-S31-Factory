#pragma once

#include <stdint.h>

static constexpr uint8_t TX = 58;
static constexpr uint8_t RX = 59;
static constexpr uint8_t SDA = 0;
static constexpr uint8_t SCL = 1;
static constexpr int8_t SS = -1;
static constexpr int8_t MOSI = -1;
static constexpr int8_t MISO = -1;
static constexpr int8_t SCK = -1;

#define BOARD_HAS_SDMMC
#define BOARD_SDMMC_SLOT 0
