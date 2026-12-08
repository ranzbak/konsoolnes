
#include "sdcard.h"
#include "bsp/storage.h"
#include "esp_err.h"
#include "esp_log.h"
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static const char* TAG = "sd_card_setup";

#define READ_BUFFER_SIZE 64

#ifdef SKIP_MENU
char* selectedRomFilename = SD_CARD_ROM_PATH "/super-mario-bros-3.nes";
#else
char* selectedRomFilename;
#endif

// The BSP owns the SD card: bsp_device_initialize() takes the LDO that
// powers it, so mount the card through the BSP storage API.
esp_err_t registerSdCard() {
    esp_err_t ret;

    ESP_LOGI(TAG, "Mounting SDcard");
    ret = bsp_storage_mount_advanced(BSP_STORAGE_TYPE_SDCARD, SD_CARD_MOUNT_POINT, 5, false);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to mount SD card: %s", esp_err_to_name(ret));
        return ret;
    }

    ESP_LOGI(TAG, "SDcard initialized");

    // Make sure the C64PRG directory exists if it doesn't already exist
    ESP_LOGI(TAG, "Checking if PRG directory exists");
    struct stat st;
    if (stat(SD_CARD_ROM_PATH, &st) != 0) {
        // directory does not exist, create it
        if (mkdir(SD_CARD_ROM_PATH, 0775) != 0) {
            ESP_LOGE(TAG, "Failed to create directory %s", SD_CARD_ROM_PATH);
            return ESP_FAIL;
        }
        ESP_LOGE(TAG, "PRG directory has been created: %s", SD_CARD_ROM_PATH);
    } else if (!S_ISDIR(st.st_mode)) {
        ESP_LOGE(TAG, "%s is not a directory", SD_CARD_ROM_PATH);
        return ESP_FAIL;
    } else {
        ESP_LOGI(TAG, "Found NES ROM directory: %s", SD_CARD_ROM_PATH);
    }

    return ESP_OK;
}

char* osd_getromdata() {
    char* romdata;

    // Open the file
    printf("Reading rom from %s\n", selectedRomFilename);
    FILE* rom      = fopen(selectedRomFilename, "rb");
    long  fileSize = -1;
    if (!rom) {
        printf("Could not read %s\n", selectedRomFilename);
        return NULL;
    }

    // First figure out how large the file is
    if (fseek(rom, 0L, SEEK_END) == 0) {
        fileSize = ftell(rom);
    }
    rewind(rom);
    // An iNES file has at least its 16 byte header
    if (fileSize < 16) {
        ESP_LOGE(TAG, "%s is too small or unreadable (%ld bytes)", selectedRomFilename, fileSize);
        fclose(rom);
        return NULL;
    }

    // Allocate RAM for the ROM data
    romdata = (char*)malloc(fileSize);
    if (romdata == NULL) {
        ESP_LOGE(TAG, "No memory for a ROM of %ld bytes", fileSize);
        fclose(rom);
        return NULL;
    }

    // Copy the file contents into EEPROM memory
    // Since the P4 has much more memory, we are not going to bother and just read to RAM
    size_t bytesRead = fread(romdata, 1, fileSize, rom);
    fclose(rom);
    if (bytesRead != (size_t)fileSize) {
        ESP_LOGE(TAG, "Read %zu of %ld bytes from %s", bytesRead, fileSize, selectedRomFilename);
        free(romdata);
        return NULL;
    }
    ESP_LOGI(TAG, "Initialized. ROM@%p size: %ld kb", romdata, fileSize / 1024);

    return (char*)romdata;
}