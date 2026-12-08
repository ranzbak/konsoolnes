#include "settings.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "nvs.h"
#include <stdio.h>
#include <string.h>

static const char* TAG       = "settings";
static const char  NAMESPACE[] = "nofrendo";

int settings_get_int(const char* key, int default_value) {
    nvs_handle_t handle;
    int32_t      value = default_value;
    if (nvs_open(NAMESPACE, NVS_READONLY, &handle) == ESP_OK) {
        nvs_get_i32(handle, key, &value);
        nvs_close(handle);
    }
    return value;
}

void settings_set_int(const char* key, int value) {
    nvs_handle_t handle;
    esp_err_t    res = nvs_open(NAMESPACE, NVS_READWRITE, &handle);
    if (res == ESP_OK) {
        res = nvs_set_i32(handle, key, value);
        if (res == ESP_OK) {
            res = nvs_commit(handle);
        }
        nvs_close(handle);
    }
    if (res != ESP_OK) {
        ESP_LOGW(TAG, "Saving %s failed: %s", key, esp_err_to_name(res));
    }
}

// NVS keys are at most 15 characters: use a CRC of the file name
static void region_key(const char* rom_filename, char key[16]) {
    const char* name = strrchr(rom_filename, '/');
    name             = name ? name + 1 : rom_filename;
    snprintf(key, 16, "rg%08lx", (unsigned long)esp_rom_crc32_le(0, (const uint8_t*)name, strlen(name)));
}

bool settings_get_region(const char* rom_filename, bool default_pal) {
    char key[16];
    region_key(rom_filename, key);
    return settings_get_int(key, default_pal ? 1 : 0) != 0;
}

void settings_set_region(const char* rom_filename, bool pal) {
    char key[16];
    region_key(rom_filename, key);
    settings_set_int(key, pal ? 1 : 0);
}
