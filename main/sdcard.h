#pragma once

#include "esp_err.h"

#define SD_CARD_MOUNT_POINT "/sdcard"
#define SD_CARD_ROM_PATH    SD_CARD_MOUNT_POINT "/nes_roms"
// #define SKIP_MENU

extern char* selectedRomFilename;

esp_err_t registerSdCard();
char*     osd_getromdata();