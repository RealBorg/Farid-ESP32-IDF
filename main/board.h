#pragma once
#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif
#ifdef CONFIG_FARID_V3
#define BOARD_NAME "Heltec V3"
#define BOARD_GNSS 0
#define BOARD_FEM 0
#define BATTERY_ON 0
#define MAX_TX_DBM 22
#else
#define BOARD_NAME "Heltec V4.3"
#define BOARD_GNSS 1
#define BOARD_FEM 1
#define BATTERY_ON 1
#define MAX_TX_DBM 28
#endif
