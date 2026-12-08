#include "gamepad.h"
#include "badge_hid_host.h"
#include "bsp/input.h"
#include "bsp/power.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char* TAG = "gamepad";

static volatile bool started = false;

static void gamepad_task(void* arg) {
    // Power the USB-C port, then start the HID host
    esp_err_t res = bsp_power_set_usb_host_boost_enabled(true);
    if (res != ESP_OK) {
        ESP_LOGW(TAG, "USB host power failed: %s", esp_err_to_name(res));
        vTaskDelete(NULL);
        return;
    }

    // A USB keyboard goes into the BSP's input queue, like the built-in one
    QueueHandle_t input_queue = NULL;
    bsp_input_get_queue(&input_queue);
    res = badge_hid_init(input_queue);
    if (res != ESP_OK) {
        ESP_LOGW(TAG, "USB HID host failed: %s", esp_err_to_name(res));
        bsp_power_set_usb_host_boost_enabled(false);
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "USB HID host started");
    started = true;
    vTaskDelete(NULL);
}

void gamepad_start(void) {
    // The HID host logs every report
    esp_log_level_set("BADGE_HID_HOST", ESP_LOG_WARN);
    xTaskCreatePinnedToCore(gamepad_task, "usb-hid", 4096, NULL, 4, NULL, 1);
}

bool gamepad_read(gamepad_buttons_t* out) {
    static bool home_held = false;

    *out = (gamepad_buttons_t){0};
    if (!started) {
        return false;
    }

    badge_hid_state_t state;
    badge_hid_get_state(&state);
    if (!state.gamepad_seen || !state.gamepad.valid) {
        return false;
    }

    const gamepad_report_t* pad = &state.gamepad;

    // Directions from the d-pad, the hat switch and the left stick
    out->up    = pad->buttons.up;
    out->down  = pad->buttons.down;
    out->left  = pad->buttons.left;
    out->right = pad->buttons.right;

    // Pads number their buttons differently. On the common SNES style pads
    // button 2 is A and button 3 is B; give the other face and shoulder
    // buttons to A and B too, so every pad has both.
    out->a      = pad->buttons.b || pad->buttons.y || pad->buttons.r1;
    out->b      = pad->buttons.a || pad->buttons.x || pad->buttons.l1;
    out->select = pad->buttons.select;
    out->start  = pad->buttons.start;

    // The home button opens and closes the in-game menu, on press only
    out->menu_pressed = pad->buttons.home && !home_held;
    home_held         = pad->buttons.home;
    return true;
}
