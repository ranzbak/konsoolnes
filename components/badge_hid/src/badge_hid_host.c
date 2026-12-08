/*
 * HID host library for gamepad and mouse input devices.
 * Contains low-level helpers for parsing raw USB HID input reports.

 * SPDX-FileCopyrightText: 2022-2025 Espressif Systems (Shanghai) CO LTD
 * SPDX-FileCopyrightText: 2025 Badge.Team
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */

/*
 * tanmatsu-descent: konsool-HID's badge_hid (as in tanmatsu-duke3d), changed so that
 * - with BADGE_HID_NO_NAVIGATION, mice and gamepads send no navigation events into the
 *   BSP queue: a game reads them from badge_hid_get_state(), and a mouse that moves while
 *   a button is held would otherwise fill the queue and drop the badge's own key releases;
 * - the space bar of a USB keyboard also sends the navigation event that the badge's
 *   own space bars send;
 * - a USB call that fails logs and gives up on that device or on the host, instead of
 *   aborting the firmware;
 * - unplugging a mouse or a keyboard releases what it held;
 * - one mouse and one gamepad: the first interface of each that connects is decoded, the
 *   layouts are replaced only while none is in use, and only that interface's unplug
 *   forgets it;
 * - the USB host stays installed when the last device is unplugged (it was uninstalled
 *   with the HID client still registered, which aborted);
 * - button presses and releases are latched (badge_hid_take_state()), so a tap, or a
 *   release and a new press, between two reads of the state is not lost.
 */

#include "badge_hid_host.h"
#include <stdio.h>
#include <string.h>
#include "badge_hid_drivers.h"
#include "bsp/input.h"
#include "esp_log.h"
#include "esp_log_level.h"
#include "usb/hid.h"
#include "usb/hid_host.h"
#include "usb/hid_usage_keyboard.h"
#include "usb/hid_usage_mouse.h"
#include "usb/usb_host.h"

static char const    TAG[]           = "BADGE_HID_HOST";

// Log a failed USB call and leave the callback; or only log it.
#define HID_CHECK(x)                                                         \
    do {                                                                     \
        const esp_err_t err_ = (x);                                          \
        if (err_ != ESP_OK) {                                                \
            ESP_LOGE(TAG, "%s failed: %s", #x, esp_err_to_name(err_));       \
            return;                                                          \
        }                                                                    \
    } while (0)
#define HID_WARN(x)                                                          \
    do {                                                                     \
        const esp_err_t err_ = (x);                                          \
        if (err_ != ESP_OK) {                                                \
            ESP_LOGW(TAG, "%s failed: %s", #x, esp_err_to_name(err_));       \
        }                                                                    \
    } while (0)
static QueueHandle_t hid_event_queue = NULL;
static QueueHandle_t bsp_event_queue = NULL;

static const mouse_driver_t* active_mouse_driver = NULL;

// What the devices last reported. Written from the USB host tasks and read by whatever draws the
// screen or runs the game. A short spinlock guards it: a retry loop on a sequence number can spin
// forever when the reader outranks a writer that was preempted mid-update on the same core.
// `sequence` is still bumped on every write, so a reader can tell that something changed.
static volatile badge_hid_state_t hid_state      = {0};
static portMUX_TYPE               hid_state_lock = portMUX_INITIALIZER_UNLOCKED;

void badge_hid_get_state(badge_hid_state_t* out) {
    if (out == NULL) {
        return;
    }
    taskENTER_CRITICAL(&hid_state_lock);
    memcpy(out, (const void*)&hid_state, sizeof(*out));
    taskEXIT_CRITICAL(&hid_state_lock);
}

void badge_hid_take_state(badge_hid_state_t* out, bool mouse, bool gamepad) {
    if (out == NULL) {
        return;
    }
    taskENTER_CRITICAL(&hid_state_lock);
    memcpy(out, (const void*)&hid_state, sizeof(*out));
    if (mouse) {
        hid_state.mouse_pressed  = 0;
        hid_state.mouse_released = 0;
    }
    if (gamepad) {
        hid_state.gamepad_pressed  = 0;
        hid_state.gamepad_released = 0;
    }
    taskEXIT_CRITICAL(&hid_state_lock);
}

/// The interfaces whose reports are decoded as the mouse and as the gamepad, or NULL. The
/// first of each that connects is the one; others are ignored until it is unplugged.
static hid_host_device_handle_t mouse_handle   = NULL;
static hid_host_device_handle_t gamepad_handle = NULL;

/// The keyboard that sent the last report: its held keys are the ones in prev_keys
static hid_host_device_handle_t keyboard_handle = NULL;

/// The interface being set up in hid_host_device_event(), and whether it was unplugged while
/// that ran (the DISCONNECTED callback runs on a task of higher priority). A handle that is
/// gone, and freed, must not become mouse_handle or gamepad_handle.
static hid_host_device_handle_t connecting      = NULL;
static bool                     connecting_gone = false;

/// Make `handle` the one in `slot`, unless it was unplugged while it was being set up
static bool claim_handle(hid_host_device_handle_t* slot, hid_host_device_handle_t handle) {
    taskENTER_CRITICAL(&hid_state_lock);
    const bool ok = connecting == handle && !connecting_gone;
    if (ok) {
        *slot = handle;
    }
    connecting = NULL;
    taskEXIT_CRITICAL(&hid_state_lock);
    return ok;
}

static void print_report_descriptor(const uint8_t* const desc, const int desc_len) {
    if (!desc || desc_len == 0) {
        ESP_LOGW(TAG, "No HID report descriptor");
        return;
    }
    ESP_LOG_BUFFER_HEX(TAG, desc, desc_len);
}

static void send_navigation_event(bsp_input_navigation_key_t key, bool state, uint32_t modifiers) {
    bsp_input_event_t event = {
        .type                      = INPUT_EVENT_TYPE_NAVIGATION,
        .args_navigation.key       = key,
        .args_navigation.modifiers = modifiers,
        .args_navigation.state     = state,
    };
    if (bsp_event_queue) {
        xQueueSend(bsp_event_queue, &event, 0);
    } else {
        ESP_LOGW(TAG, "No BSP event queue!");
    }
}

static void send_keyboard_event(char ascii, char const* utf8, uint32_t modifiers) {
    bsp_input_event_t event = {
        .type                    = INPUT_EVENT_TYPE_KEYBOARD,
        .args_keyboard.ascii     = ascii,
        .args_keyboard.modifiers = modifiers,
    };
    if (utf8 != NULL) {
        // The BSP carries the UTF-8 sequence in the event itself rather than pointing at ours
        strlcpy(event.args_keyboard.utf8, utf8, sizeof(event.args_keyboard.utf8));
    }
    if (bsp_event_queue) {
        xQueueSend(bsp_event_queue, &event, 0);
    } else {
        ESP_LOGW(TAG, "No BSP event queue!");
    }
}

/**
 * @brief HID Host Device callback
 *
 * Puts new HID Device event to the queue
 *
 * @param[in] hid_device_handle HID Device handle
 * @param[in] event             HID Device event
 * @param[in] arg               Not used
 */
void hid_host_device_callback(hid_host_device_handle_t hid_device_handle, const hid_host_driver_event_t event,
                              void* arg) {
    const app_event_queue_t evt_queue = {.event_group            = APP_EVENT_HID_HOST,
                                         // HID Host Device related info
                                         .hid_host_device.handle = hid_device_handle,
                                         .hid_host_device.event  = event,
                                         .hid_host_device.arg    = arg};

    ESP_LOGI(TAG, "Event");

    QueueHandle_t queue = hid_event_queue;  // read once: shutdown clears it from another task
    if (queue) {
        xQueueSend(queue, &evt_queue, 0);
    } else {
        ESP_LOGW(TAG, "Event queue not found!");
    }
}

/**
 * @brief HID Protocol string names
 */
static const char* hid_proto_name_str[] = {"NONE", "KEYBOARD", "MOUSE"};

/**
 * @brief USB HID Host Mouse Interface report callback handler
 *
 * @param[in] data    Pointer to input report data buffer
 * @param[in] length  Length of input report data buffer
 */
static void hid_host_mouse_report_callback(const uint8_t* const data, const int length) {
    if (length < sizeof(hid_mouse_input_report_boot_t)) {
        ESP_LOGW(TAG, "Mouse report too short (%i)", length);
        return;
    }

    mouse_report_t mouse_report = handle_mouse_event(data, length);
    if (!mouse_report.valid) {
        return;  // not a mouse report: keep the buttons as they are
    }

    taskENTER_CRITICAL(&hid_state_lock);
    hid_state.sequence++;
    hid_state.mouse_seen     = true;
    hid_state.mouse_pressed  |= mouse_report.buttons.val & ~hid_state.mouse.buttons.val;
    hid_state.mouse_released |= hid_state.mouse.buttons.val & ~mouse_report.buttons.val;
    hid_state.mouse           = mouse_report;
    hid_state.mouse_x      += mouse_report.x_displacement;
    hid_state.mouse_y      += mouse_report.y_displacement;
    hid_state.mouse_tilt   += mouse_report.tilt;
    hid_state.mouse_scroll += mouse_report.scroll;
    taskEXIT_CRITICAL(&hid_state_lock);

#ifndef BADGE_HID_NO_NAVIGATION
    if (mouse_report.x_displacement > 100) {
        send_navigation_event(BSP_INPUT_NAVIGATION_KEY_RIGHT, 1, 0);
    } else if (mouse_report.x_displacement < -100) {
        send_navigation_event(BSP_INPUT_NAVIGATION_KEY_LEFT, 1, 0);
    }

    if (mouse_report.y_displacement > 100) {
        send_navigation_event(BSP_INPUT_NAVIGATION_KEY_DOWN, 1, 0);
    } else if (mouse_report.y_displacement < -100) {
        send_navigation_event(BSP_INPUT_NAVIGATION_KEY_UP, 1, 0);
    }

    if (mouse_report.scroll > 1) {
        send_navigation_event(BSP_INPUT_NAVIGATION_KEY_PGUP, 1, 0);
    } else if (mouse_report.scroll < -1) {
        send_navigation_event(BSP_INPUT_NAVIGATION_KEY_PGDN, 1, 0);
    }

    if (mouse_report.buttons.button1) {
        send_navigation_event(BSP_INPUT_NAVIGATION_KEY_GAMEPAD_A, 1, 0);
    }
    if (mouse_report.buttons.button2) {
        send_navigation_event(BSP_INPUT_NAVIGATION_KEY_GAMEPAD_B, 1, 0);
    }
#endif

    ESP_LOGD(TAG, "Mouse X: %06d\tY: %06d\t|%c|%c|%c| Scroll: %03d Tilt: %03d", hid_state.mouse_x, hid_state.mouse_y,
             (mouse_report.buttons.button1 ? 'o' : ' '), (mouse_report.buttons.button3 ? 'o' : ' '),
             (mouse_report.buttons.button2 ? 'o' : ' '), hid_state.mouse_tilt, hid_state.mouse_scroll);
}

static void print_gamepad_report(const gamepad_report_t* rpt, int length) {
    char line1[64], line2[64], button_line[128];

    snprintf(line1, sizeof(line1), "Report ID: 0x%02X | Length: %2d", rpt->report_id, length);
    snprintf(line2, sizeof(line2), "Axes: LX=%3d LY=%3d RX=%3d RY=%3d LT=%3d RT=%3d", rpt->lx, rpt->ly, rpt->rx,
             rpt->ry, rpt->lt, rpt->rt);

    const char* btn_labels[] = {"A",  "B",  "X",      "Y",     "L1",   "R1",   "L2",    "R2", "L3",  "R3",
                                "L4", "R4", "Select", "Start", "Home", "Left", "Right", "Up", "Down"};
    const bool  btn_states[] = {rpt->buttons.a,      rpt->buttons.b,     rpt->buttons.x,    rpt->buttons.y,
                                rpt->buttons.l1,     rpt->buttons.r1,    rpt->buttons.l2,   rpt->buttons.r2,
                                rpt->buttons.l3,     rpt->buttons.r3,    rpt->buttons.l4,   rpt->buttons.r4,
                                rpt->buttons.select, rpt->buttons.start, rpt->buttons.home, rpt->buttons.left,
                                rpt->buttons.right,  rpt->buttons.up,    rpt->buttons.down};

    button_line[0] = '\0';
    strcat(button_line, "Buttons:");
    for (int i = 0; i < sizeof(btn_labels) / sizeof(btn_labels[0]); i++) {
        if (btn_states[i]) {
            strcat(button_line, " ");
            strcat(button_line, btn_labels[i]);
        }
    }

    ESP_LOGD(TAG, "%s", button_line);
    ESP_LOGD(TAG, "%s", line1);
    ESP_LOGD(TAG, "%s", line2);
}

// What the gamepad reported last, so a report can be turned into presses and releases. A report
// says which buttons are down, not which ones changed: holding a button repeats the same report,
// and letting go sends one with the bit clear and nothing else. Navigating a menu only ever needed
// the press, but a game needs the release just as much, so the difference is what gets sent on.
static uint32_t previous_buttons = 0;

/// @brief Send a press for every button that went down and a release for every one that came up
///
/// The stick, the hat switch and a d-pad hiding in the buttons all arrive as the same four
/// directions, so which of them a pad has does not matter here.
static void emit_button_changes(uint32_t now) {
    // Asking the struct where a button sits rather than writing the bit number down, so that
    // reordering the bitfield cannot quietly remap the buttons.
#define BTN_MASK(name) (((gamepad_report_t){.buttons = {.name = 1}}).buttons.val)
    const struct {
        uint32_t                   mask;
        bsp_input_navigation_key_t key;
    } nav_buttons[] = {
        {BTN_MASK(up),     BSP_INPUT_NAVIGATION_KEY_UP        },
        {BTN_MASK(down),   BSP_INPUT_NAVIGATION_KEY_DOWN      },
        {BTN_MASK(left),   BSP_INPUT_NAVIGATION_KEY_LEFT      },
        {BTN_MASK(right),  BSP_INPUT_NAVIGATION_KEY_RIGHT     },
        {BTN_MASK(a),      BSP_INPUT_NAVIGATION_KEY_GAMEPAD_A },
        {BTN_MASK(b),      BSP_INPUT_NAVIGATION_KEY_GAMEPAD_B },
        {BTN_MASK(x),      BSP_INPUT_NAVIGATION_KEY_GAMEPAD_X },
        {BTN_MASK(y),      BSP_INPUT_NAVIGATION_KEY_GAMEPAD_Y },
        {BTN_MASK(start),  BSP_INPUT_NAVIGATION_KEY_START     },
        {BTN_MASK(select), BSP_INPUT_NAVIGATION_KEY_SELECT    },
    };
#undef BTN_MASK

    uint32_t changed = now ^ previous_buttons;
    previous_buttons = now;

#ifndef BADGE_HID_NO_NAVIGATION
    for (size_t i = 0; i < sizeof(nav_buttons) / sizeof(nav_buttons[0]); i++) {
        if (changed & nav_buttons[i].mask) {
            send_navigation_event(nav_buttons[i].key, (now & nav_buttons[i].mask) != 0, 0);
        }
    }
#else
    (void)changed;
    (void)nav_buttons;
#endif
}

/// @brief Let go of everything that was still held
///
/// A pad unplugged mid press never sends the report that would have released the button, so the
/// release is sent here instead. Without it a game keeps running right into a wall forever.
static void release_held_buttons(void) {
    emit_button_changes(0);
}

/**
 * @brief USB HID Host Generic Interface report callback handler
 *
 * 'generic' means anything else than mouse or keyboard
 *
 * @param[in] data    Pointer to input report data buffer
 * @param[in] length  Length of input report data buffer
 */
static void hid_host_generic_report_callback(const uint8_t* const data, const int length) {
    ESP_LOGI(TAG, "Received generic report (%d bytes)", length);
    gamepad_report_t rpt = handle_gamepad_event(data, length);
    if (!rpt.valid) {
        // Not a gamepad input report (media keys, battery, vendor data, ...): keep the last good
        // state and do not release held buttons over it.
        return;
    }

    taskENTER_CRITICAL(&hid_state_lock);
    hid_state.sequence++;
    hid_state.gamepad_pressed  |= rpt.usage_buttons & ~hid_state.gamepad.usage_buttons;
    hid_state.gamepad_released |= hid_state.gamepad.usage_buttons & ~rpt.usage_buttons;
    hid_state.gamepad_seen      = true;
    hid_state.gamepad           = rpt;
    taskEXIT_CRITICAL(&hid_state_lock);

    emit_button_changes(rpt.buttons.val);

    print_gamepad_report(&rpt, length);
}

/**
 * @brief Scancode to ascii table
 */
const uint8_t keycode2ascii[57][2] = {
    {0, 0},                                               /* HID_KEY_NO_PRESS        */
    {0, 0},                                               /* HID_KEY_ROLLOVER        */
    {0, 0},                                               /* HID_KEY_POST_FAIL       */
    {0, 0},                                               /* HID_KEY_ERROR_UNDEFINED */
    {'a', 'A'},                                           /* HID_KEY_A               */
    {'b', 'B'},                                           /* HID_KEY_B               */
    {'c', 'C'},                                           /* HID_KEY_C               */
    {'d', 'D'},                                           /* HID_KEY_D               */
    {'e', 'E'},                                           /* HID_KEY_E               */
    {'f', 'F'},                                           /* HID_KEY_F               */
    {'g', 'G'},                                           /* HID_KEY_G               */
    {'h', 'H'},                                           /* HID_KEY_H               */
    {'i', 'I'},                                           /* HID_KEY_I               */
    {'j', 'J'},                                           /* HID_KEY_J               */
    {'k', 'K'},                                           /* HID_KEY_K               */
    {'l', 'L'},                                           /* HID_KEY_L               */
    {'m', 'M'},                                           /* HID_KEY_M               */
    {'n', 'N'},                                           /* HID_KEY_N               */
    {'o', 'O'},                                           /* HID_KEY_O               */
    {'p', 'P'},                                           /* HID_KEY_P               */
    {'q', 'Q'},                                           /* HID_KEY_Q               */
    {'r', 'R'},                                           /* HID_KEY_R               */
    {'s', 'S'},                                           /* HID_KEY_S               */
    {'t', 'T'},                                           /* HID_KEY_T               */
    {'u', 'U'},                                           /* HID_KEY_U               */
    {'v', 'V'},                                           /* HID_KEY_V               */
    {'w', 'W'},                                           /* HID_KEY_W               */
    {'x', 'X'},                                           /* HID_KEY_X               */
    {'y', 'Y'},                                           /* HID_KEY_Y               */
    {'z', 'Z'},                                           /* HID_KEY_Z               */
    {'1', '!'},                                           /* HID_KEY_1               */
    {'2', '@'},                                           /* HID_KEY_2               */
    {'3', '#'},                                           /* HID_KEY_3               */
    {'4', '$'},                                           /* HID_KEY_4               */
    {'5', '%'},                                           /* HID_KEY_5               */
    {'6', '^'},                                           /* HID_KEY_6               */
    {'7', '&'},                                           /* HID_KEY_7               */
    {'8', '*'},                                           /* HID_KEY_8               */
    {'9', '('},                                           /* HID_KEY_9               */
    {'0', ')'},                                           /* HID_KEY_0               */
    {KEYBOARD_ENTER_MAIN_CHAR, KEYBOARD_ENTER_MAIN_CHAR}, /* HID_KEY_ENTER           */
    {0, 0},                                               /* HID_KEY_ESC             */
    {'\b', 0},                                            /* HID_KEY_DEL             */
    {0, 0},                                               /* HID_KEY_TAB             */
    {' ', ' '},                                           /* HID_KEY_SPACE           */
    {'-', '_'},                                           /* HID_KEY_MINUS           */
    {'=', '+'},                                           /* HID_KEY_EQUAL           */
    {'[', '{'},                                           /* HID_KEY_OPEN_BRACKET    */
    {']', '}'},                                           /* HID_KEY_CLOSE_BRACKET   */
    {'\\', '|'},                                          /* HID_KEY_BACK_SLASH      */
    {'\\', '|'},
    /* HID_KEY_SHARP           */  // HOTFIX: for NonUS Keyboards repeat HID_KEY_BACK_SLASH
    {';', ':'},                    /* HID_KEY_COLON           */
    {'\'', '"'},                   /* HID_KEY_QUOTE           */
    {'`', '~'},                    /* HID_KEY_TILDE           */
    {',', '<'},                    /* HID_KEY_LESS            */
    {'.', '>'},                    /* HID_KEY_GREATER         */
    {'/', '?'}                     /* HID_KEY_SLASH           */
};

/**
 * @brief HID Keyboard modifier verification for capitalization application (right or left shift)
 *
 * @param[in] modifier
 * @return true  Modifier was pressed (left or right shift)
 * @return false Modifier was not pressed (left or right shift)
 *
 */
static inline bool hid_keyboard_is_modifier_shift(uint8_t modifier) {
    if (((modifier & HID_LEFT_SHIFT) == HID_LEFT_SHIFT) || ((modifier & HID_RIGHT_SHIFT) == HID_RIGHT_SHIFT)) {
        return true;
    }
    return false;
}

/**
 * @brief HID Keyboard get char symbol from key code
 *
 * @param[in] modifier  Keyboard modifier data
 * @param[in] key_code  Keyboard key code
 * @param[in] key_char  Pointer to key char data
 *
 * @return true  Key scancode converted successfully
 * @return false Key scancode unknown
 */
static inline bool hid_keyboard_get_char(uint8_t modifier, uint8_t key_code, unsigned char* key_char) {
    uint8_t mod = (hid_keyboard_is_modifier_shift(modifier)) ? 1 : 0;

    if ((key_code >= HID_KEY_A) && (key_code <= HID_KEY_SLASH)) {
        *key_char = keycode2ascii[key_code][mod];
    } else {
        // All other key pressed
        return false;
    }

    return true;
}

/// @brief Map a HID keyboard usage to the PC set 1 scancode the BSP uses for its own keyboard
///
/// Apps read the built-in keyboard as scancodes with press and release, so a USB keyboard that
/// arrives the same way works in every app without knowing which keyboard moved.
static uint32_t usage_to_scancode(uint8_t usage) {
    switch (usage) {
        case 0x04: return BSP_INPUT_SCANCODE_A;
        case 0x05: return BSP_INPUT_SCANCODE_B;
        case 0x06: return BSP_INPUT_SCANCODE_C;
        case 0x07: return BSP_INPUT_SCANCODE_D;
        case 0x08: return BSP_INPUT_SCANCODE_E;
        case 0x09: return BSP_INPUT_SCANCODE_F;
        case 0x0A: return BSP_INPUT_SCANCODE_G;
        case 0x0B: return BSP_INPUT_SCANCODE_H;
        case 0x0C: return BSP_INPUT_SCANCODE_I;
        case 0x0D: return BSP_INPUT_SCANCODE_J;
        case 0x0E: return BSP_INPUT_SCANCODE_K;
        case 0x0F: return BSP_INPUT_SCANCODE_L;
        case 0x10: return BSP_INPUT_SCANCODE_M;
        case 0x11: return BSP_INPUT_SCANCODE_N;
        case 0x12: return BSP_INPUT_SCANCODE_O;
        case 0x13: return BSP_INPUT_SCANCODE_P;
        case 0x14: return BSP_INPUT_SCANCODE_Q;
        case 0x15: return BSP_INPUT_SCANCODE_R;
        case 0x16: return BSP_INPUT_SCANCODE_S;
        case 0x17: return BSP_INPUT_SCANCODE_T;
        case 0x18: return BSP_INPUT_SCANCODE_U;
        case 0x19: return BSP_INPUT_SCANCODE_V;
        case 0x1A: return BSP_INPUT_SCANCODE_W;
        case 0x1B: return BSP_INPUT_SCANCODE_X;
        case 0x1C: return BSP_INPUT_SCANCODE_Y;
        case 0x1D: return BSP_INPUT_SCANCODE_Z;
        case 0x1E: return BSP_INPUT_SCANCODE_1;
        case 0x1F: return BSP_INPUT_SCANCODE_2;
        case 0x20: return BSP_INPUT_SCANCODE_3;
        case 0x21: return BSP_INPUT_SCANCODE_4;
        case 0x22: return BSP_INPUT_SCANCODE_5;
        case 0x23: return BSP_INPUT_SCANCODE_6;
        case 0x24: return BSP_INPUT_SCANCODE_7;
        case 0x25: return BSP_INPUT_SCANCODE_8;
        case 0x26: return BSP_INPUT_SCANCODE_9;
        case 0x27: return BSP_INPUT_SCANCODE_0;
        case 0x28: return BSP_INPUT_SCANCODE_ENTER;
        case 0x29: return BSP_INPUT_SCANCODE_ESC;
        case 0x2A: return BSP_INPUT_SCANCODE_BACKSPACE;
        case 0x2B: return BSP_INPUT_SCANCODE_TAB;
        case 0x2C: return BSP_INPUT_SCANCODE_SPACE;
        case 0x2D: return BSP_INPUT_SCANCODE_MINUS;
        case 0x2E: return BSP_INPUT_SCANCODE_EQUAL;
        case 0x2F: return BSP_INPUT_SCANCODE_LEFTBRACE;
        case 0x30: return BSP_INPUT_SCANCODE_RIGHTBRACE;
        case 0x31: return BSP_INPUT_SCANCODE_BACKSLASH;
        case 0x33: return BSP_INPUT_SCANCODE_SEMICOLON;
        case 0x34: return BSP_INPUT_SCANCODE_APOSTROPHE;
        case 0x35: return BSP_INPUT_SCANCODE_GRAVE;
        case 0x36: return BSP_INPUT_SCANCODE_COMMA;
        case 0x37: return BSP_INPUT_SCANCODE_DOT;
        case 0x38: return BSP_INPUT_SCANCODE_SLASH;
        case 0x39: return BSP_INPUT_SCANCODE_CAPSLOCK;
        case 0x3A: return BSP_INPUT_SCANCODE_F1;
        case 0x3B: return BSP_INPUT_SCANCODE_F2;
        case 0x3C: return BSP_INPUT_SCANCODE_F3;
        case 0x3D: return BSP_INPUT_SCANCODE_F4;
        case 0x3E: return BSP_INPUT_SCANCODE_F5;
        case 0x3F: return BSP_INPUT_SCANCODE_F6;
        case 0x40: return BSP_INPUT_SCANCODE_F7;
        case 0x41: return BSP_INPUT_SCANCODE_F8;
        case 0x42: return BSP_INPUT_SCANCODE_F9;
        case 0x43: return BSP_INPUT_SCANCODE_F10;
        case 0x44: return BSP_INPUT_SCANCODE_F11;
        case 0x45: return BSP_INPUT_SCANCODE_F12;
        case 0x49: return BSP_INPUT_SCANCODE_ESCAPED_GREY_INSERT;
        case 0x4A: return BSP_INPUT_SCANCODE_ESCAPED_GREY_HOME;
        case 0x4B: return BSP_INPUT_SCANCODE_ESCAPED_GREY_PGUP;
        case 0x4C: return BSP_INPUT_SCANCODE_ESCAPED_GREY_DEL;
        case 0x4D: return BSP_INPUT_SCANCODE_ESCAPED_GREY_END;
        case 0x4E: return BSP_INPUT_SCANCODE_ESCAPED_GREY_PGDN;
        case 0x4F: return BSP_INPUT_SCANCODE_ESCAPED_GREY_RIGHT;
        case 0x50: return BSP_INPUT_SCANCODE_ESCAPED_GREY_LEFT;
        case 0x51: return BSP_INPUT_SCANCODE_ESCAPED_GREY_DOWN;
        case 0x52: return BSP_INPUT_SCANCODE_ESCAPED_GREY_UP;
        case 0x54: return BSP_INPUT_SCANCODE_ESCAPED_GREY_KPSLASH;
        case 0x55: return BSP_INPUT_SCANCODE_KPASTERISK;
        case 0x56: return BSP_INPUT_SCANCODE_KPMINUS;
        case 0x57: return BSP_INPUT_SCANCODE_KPPLUS;
        case 0x58: return BSP_INPUT_SCANCODE_ESCAPED_KPENTER;
        case 0x59: return BSP_INPUT_SCANCODE_KP1;
        case 0x5A: return BSP_INPUT_SCANCODE_KP2;
        case 0x5B: return BSP_INPUT_SCANCODE_KP3;
        case 0x5C: return BSP_INPUT_SCANCODE_KP4;
        case 0x5D: return BSP_INPUT_SCANCODE_KP5;
        case 0x5E: return BSP_INPUT_SCANCODE_KP6;
        case 0x5F: return BSP_INPUT_SCANCODE_KP7;
        case 0x60: return BSP_INPUT_SCANCODE_KP8;
        case 0x61: return BSP_INPUT_SCANCODE_KP9;
        case 0x62: return BSP_INPUT_SCANCODE_KP0;
        case 0x63: return BSP_INPUT_SCANCODE_KPDOT;
        default: return BSP_INPUT_SCANCODE_NONE;
    }
}

static void send_scancode(uint32_t scancode, bool pressed) {
    if (scancode == BSP_INPUT_SCANCODE_NONE || bsp_event_queue == NULL) {
        return;
    }
    bsp_input_event_t event = {
        .type                   = INPUT_EVENT_TYPE_SCANCODE,
        .args_scancode.scancode = scancode | (pressed ? 0 : BSP_INPUT_SCANCODE_RELEASE_MODIFIER),
    };
    xQueueSend(bsp_event_queue, &event, 0);
}

/// Modifier bits of a boot keyboard report, in bit order
static const uint32_t modifier_scancodes[8] = {
    BSP_INPUT_SCANCODE_LEFTCTRL,       BSP_INPUT_SCANCODE_LEFTSHIFT,     BSP_INPUT_SCANCODE_LEFTALT,
    BSP_INPUT_SCANCODE_ESCAPED_LEFTMETA, BSP_INPUT_SCANCODE_ESCAPED_RCTRL, BSP_INPUT_SCANCODE_RIGHTSHIFT,
    BSP_INPUT_SCANCODE_ESCAPED_RALT,   BSP_INPUT_SCANCODE_ESCAPED_RIGHTMETA,
};

/**
 * @brief Key Event. Key event with the key code, state and modifier.
 *
 * @param[in] key_event Pointer to Key Event structure
 *
 */
static void key_event_callback(key_event_t* key_event) {
    const bool pressed = key_event->state == KEY_STATE_PRESSED;
    send_scancode(usage_to_scancode(key_event->key_code), pressed);
    if (key_event->key_code == 0x2C) {
        // The badge's own space bars send a navigation event as well as the scancode, and
        // apps that tell the three space bars apart listen for that.
        send_navigation_event(BSP_INPUT_NAVIGATION_KEY_SPACE_M, pressed, 0);
    }
}

/**
 * @brief Key buffer scan code search.
 *
 * @param[in] src       Pointer to source buffer where to search
 * @param[in] key       Key scancode to search
 * @param[in] length    Size of the source buffer
 */
static inline bool key_found(const uint8_t* const src, uint8_t key, unsigned int length) {
    for (unsigned int i = 0; i < length; i++) {
        if (src[i] == key) {
            return true;
        }
    }
    return false;
}

/// The keys and modifiers the keyboard holds down, from its last report
static uint8_t prev_keys[HID_KEYBOARD_KEY_MAX] = {0};
static uint8_t prev_modifiers                  = 0;

/// The keyboard is gone: release what it held, or the game keeps it pressed for good.
static void keyboard_release_all(void) {
    for (int bit = 0; bit < 8; bit++) {
        if (prev_modifiers & (1u << bit)) {
            send_scancode(modifier_scancodes[bit], false);
        }
    }
    prev_modifiers = 0;
    for (int i = 0; i < HID_KEYBOARD_KEY_MAX; i++) {
        if (prev_keys[i] > HID_KEY_ERROR_UNDEFINED) {
            key_event_t key_event = {.key_code = prev_keys[i], .modifier = 0, .state = KEY_STATE_RELEASED};
            key_event_callback(&key_event);
        }
        prev_keys[i] = 0;
    }
}

static void hid_host_keyboard_report_callback(const uint8_t* data, size_t length) {
    hid_keyboard_input_report_boot_t* kb_report = (hid_keyboard_input_report_boot_t*)data;

    if (length < sizeof(hid_keyboard_input_report_boot_t)) {
        ESP_LOGW(TAG, "Keyboard report too small!");
        return;
    }

    key_event_t key_event;

    // Too many keys at once: the report says so in every slot and holds no real state. Treating
    // it as one would release every held key.
    if (kb_report->key[0] == HID_KEY_ROLLOVER) {
        return;
    }

    uint8_t modifiers_changed = kb_report->modifier.val ^ prev_modifiers;
    for (int bit = 0; bit < 8; bit++) {
        if (modifiers_changed & (1u << bit)) {
            send_scancode(modifier_scancodes[bit], (kb_report->modifier.val & (1u << bit)) != 0);
        }
    }
    prev_modifiers = kb_report->modifier.val;

    for (int i = 0; i < HID_KEYBOARD_KEY_MAX; i++) {

        // key has been released verification
        if (prev_keys[i] > HID_KEY_ERROR_UNDEFINED && !key_found(kb_report->key, prev_keys[i], HID_KEYBOARD_KEY_MAX)) {
            key_event.key_code = prev_keys[i];
            key_event.modifier = 0;
            key_event.state    = KEY_STATE_RELEASED;
            key_event_callback(&key_event);
        }

        // key has been pressed verification
        if (kb_report->key[i] > HID_KEY_ERROR_UNDEFINED &&
            !key_found(prev_keys, kb_report->key[i], HID_KEYBOARD_KEY_MAX)) {
            key_event.key_code = kb_report->key[i];
            key_event.modifier = kb_report->modifier.val;
            key_event.state    = KEY_STATE_PRESSED;
            key_event_callback(&key_event);
        }
    }

    memcpy(prev_keys, &kb_report->key, HID_KEYBOARD_KEY_MAX);
}

/**
 * @brief USB HID Host interface callback
 *
 * @param[in] hid_device_handle  HID Device handle
 * @param[in] event              HID Host interface event
 * @param[in] arg                Pointer to arguments, does not used
 */
static void hid_host_interface_callback(hid_host_device_handle_t         hid_device_handle,
                                        const hid_host_interface_event_t event, void* arg) {
    uint8_t               data[64]    = {0};
    size_t                data_length = 0;
    hid_host_dev_params_t dev_params;
    HID_CHECK(hid_host_device_get_params(hid_device_handle, &dev_params));

    switch (event) {
        case HID_HOST_INTERFACE_EVENT_INPUT_REPORT:
            ESP_LOGD(TAG, "HID Device, protocol '%s' INPUT_REPORT", hid_proto_name_str[dev_params.proto]);
            HID_CHECK(hid_host_device_get_raw_input_report_data(hid_device_handle, data, sizeof(data), &data_length));

            // print_report_descriptor(hid_device_handle);

            if (hid_device_handle == mouse_handle) {
                hid_host_mouse_report_callback(data, data_length);
            } else if (HID_SUBCLASS_BOOT_INTERFACE == dev_params.sub_class &&
                       HID_PROTOCOL_KEYBOARD == dev_params.proto) {
                keyboard_handle = hid_device_handle;
                hid_host_keyboard_report_callback(data, data_length);
            } else if (hid_device_handle == gamepad_handle) {
                hid_host_generic_report_callback(data, data_length);
            }

            break;
        case HID_HOST_INTERFACE_EVENT_DISCONNECTED:
            ESP_LOGI(TAG, "HID Device, protocol '%s' DISCONNECTED", hid_proto_name_str[dev_params.proto]);
            HID_WARN(hid_host_device_close(hid_device_handle));
            if (hid_device_handle == keyboard_handle) {
                // Only the keyboard whose keys prev_keys holds: another one may still hold keys
                keyboard_handle = NULL;
                keyboard_release_all();
            }
            if (hid_device_handle == gamepad_handle) {
                release_held_buttons();
            }
            taskENTER_CRITICAL(&hid_state_lock);
            if (hid_device_handle == connecting) {
                connecting_gone = true;
            }
            hid_state.sequence++;
            hid_state.device_connected = false;
            if (hid_device_handle == mouse_handle) {
                // The mouse is gone: let go of its buttons.
                mouse_handle                 = NULL;
                hid_state.mouse_released    |= hid_state.mouse.buttons.val;
                hid_state.mouse.buttons.val  = 0;
            }
            if (hid_device_handle == gamepad_handle) {
                // The pad is gone: forget its last report, so a keyboard that connects later does
                // not bring a stale stick position back to life.
                gamepad_handle               = NULL;
                hid_state.gamepad_released  |= hid_state.gamepad.usage_buttons;
                hid_state.gamepad_seen = false;
                memset((void*)&hid_state.gamepad, 0, sizeof(hid_state.gamepad));
                hid_state.gamepad.lx = hid_state.gamepad.ly = 128;
                hid_state.gamepad.rx = hid_state.gamepad.ry = 128;
            }
            taskEXIT_CRITICAL(&hid_state_lock);
            break;
        case HID_HOST_INTERFACE_EVENT_TRANSFER_ERROR:
            ESP_LOGI(TAG, "HID Device, protocol '%s' TRANSFER_ERROR", hid_proto_name_str[dev_params.proto]);
            break;
        default:
            ESP_LOGE(TAG, "HID Device, protocol '%s' Unhandled event", hid_proto_name_str[dev_params.proto]);
            break;
    }
}

// Function to convert wide string to regular UTF-8 (if needed)
static void utf16le_to_ascii(char* dest, const wchar_t* src, size_t max_len) {
    size_t i;
    for (i = 0; i < max_len - 1 && src[i]; i++) {
        uint16_t ch = (uint16_t)src[i];
        dest[i]     = (ch < 128) ? (char)ch : '?';  // replace non-ASCII with '?'
    }
    dest[i] = '\0';
}

void badge_hid_register_mouse_driver(const mouse_driver_t* driver) {
    active_mouse_driver = driver;
}

void badge_hid_unregister_mouse_driver(void) {
    active_mouse_driver = NULL;
}

/**
 * @brief USB HID Host Device event
 *
 * @param[in] hid_device_handle  HID Device handle
 * @param[in] event              HID Host Device event
 * @param[in] arg                Pointer to arguments, does not used
 */
static void hid_host_device_event(hid_host_device_handle_t hid_device_handle, const hid_host_driver_event_t event,
                                  void* arg) {
    hid_host_dev_params_t dev_params;
    HID_CHECK(hid_host_device_get_params(hid_device_handle, &dev_params));

    switch (event) {
        case HID_HOST_DRIVER_EVENT_CONNECTED:
            ESP_LOGI(TAG, "HID Device, protocol '%s' CONNECTED", hid_proto_name_str[dev_params.proto]);

            taskENTER_CRITICAL(&hid_state_lock);
            connecting      = hid_device_handle;
            connecting_gone = false;
            taskEXIT_CRITICAL(&hid_state_lock);

            const hid_host_device_config_t dev_config = {.callback = hid_host_interface_callback, .callback_arg = NULL};
            HID_CHECK(hid_host_device_open(hid_device_handle, &dev_config));

            if (HID_SUBCLASS_BOOT_INTERFACE == dev_params.sub_class) {
                if (HID_PROTOCOL_KEYBOARD == dev_params.proto) {
                    HID_WARN(hid_class_request_set_protocol(hid_device_handle, HID_REPORT_PROTOCOL_BOOT));
                    HID_WARN(hid_class_request_set_idle(hid_device_handle, 0, 0));
                } else if (HID_PROTOCOL_MOUSE == dev_params.proto) {  // Luxury mouse support
                    HID_WARN(hid_class_request_set_protocol(hid_device_handle, HID_REPORT_PROTOCOL_REPORT));
                }
            }
            HID_CHECK(hid_host_device_start(hid_device_handle));

            hid_host_dev_info_t info;
            HID_CHECK(hid_host_get_device_info(hid_device_handle, &info));

            char manufacturer[HID_STR_DESC_MAX_LENGTH];
            char product[HID_STR_DESC_MAX_LENGTH];
            utf16le_to_ascii(manufacturer, info.iManufacturer, HID_STR_DESC_MAX_LENGTH);
            utf16le_to_ascii(product, info.iProduct, HID_STR_DESC_MAX_LENGTH);

            ESP_LOGI(TAG, "VID:PID %04X:%04X\tManufacturer: %s\tProduct: %s", info.VID, info.PID, manufacturer,
                     product);

            taskENTER_CRITICAL(&hid_state_lock);
            hid_state.sequence++;
            hid_state.device_connected = true;
            hid_state.vid              = info.VID;
            hid_state.pid              = info.PID;
            strlcpy((char*)hid_state.protocol, hid_proto_name_str[dev_params.proto], sizeof(hid_state.protocol));
            strlcpy((char*)hid_state.manufacturer, manufacturer, sizeof(hid_state.manufacturer));
            strlcpy((char*)hid_state.product, product, sizeof(hid_state.product));
            taskEXIT_CRITICAL(&hid_state_lock);

            size_t         desc_len = 0;
            const uint8_t* desc     = hid_host_get_report_descriptor(hid_device_handle, &desc_len);

            // The layouts are replaced only while no mouse or pad uses them, so no report is
            // decoded with a half-copied layout; the handle is set after the copy.
            bool is_gamepad = false;
            if (HID_PROTOCOL_KEYBOARD == dev_params.proto) {
                decode_descriptor_register_driver(desc, desc_len, dev_params.proto, info.VID, info.PID);
            } else if (HID_PROTOCOL_MOUSE == dev_params.proto) {
                if (mouse_handle != NULL) {
                    ESP_LOGW(TAG, "A mouse is already in use, ignoring this one");
                } else if (decode_descriptor_register_driver(desc, desc_len, dev_params.proto, info.VID,
                                                             info.PID) == ESP_OK &&
                           !claim_handle(&mouse_handle, hid_device_handle)) {
                    ESP_LOGW(TAG, "The mouse was unplugged while it connected");
                }
            } else if (gamepad_handle != NULL) {
                ESP_LOGI(TAG, "A gamepad is already in use, ignoring this interface");
            } else if (decode_descriptor_register_driver(desc, desc_len, dev_params.proto, info.VID, info.PID) ==
                       ESP_OK) {
                is_gamepad = claim_handle(&gamepad_handle, hid_device_handle);
                if (!is_gamepad) {
                    ESP_LOGW(TAG, "The gamepad was unplugged while it connected");
                }
            }

            // Some gamepads enumerate, hand out a report descriptor and then say nothing at all
            // until they are asked to start reporting. The hid-host component knows which ones
            // and what to send; sending it is up to us, since we hold the USB handle.
            const hid_gamepad_quirk_t* quirk = is_gamepad ? badge_hid_gamepad_quirk() : NULL;
            if (quirk != NULL && quirk->enable_report != NULL) {
                uint8_t enable[8]  = {0};
                size_t  enable_len = quirk->enable_report_length;
                if (enable_len > sizeof(enable)) {
                    enable_len = sizeof(enable);
                }
                memcpy(enable, quirk->enable_report, enable_len);
                ESP_LOGI(TAG, "%s needs a nudge before it reports, sending it", quirk->name);
                HID_WARN(hid_class_request_set_report(hid_device_handle, HID_REPORT_TYPE_FEATURE,
                                                             quirk->enable_report_id, enable, enable_len));
            }

            if (ESP_LOG_ENABLED(ESP_LOG_DEBUG)) {
                print_report_descriptor(desc, desc_len);
            }
            break;
        default:
            break;
    }
}

/**
 * @brief Start USB Host install and handle common USB host library events
 *
 * @param[in] arg  Not used
 */
static void hid_client_task(void* arg) {
    app_event_queue_t evt_queue;
    (void)arg;

    ESP_LOGI(TAG, "HID Driver installed");

    while (true) {
        if (xQueueReceive(hid_event_queue, &evt_queue, portMAX_DELAY)) {
            if (APP_EVENT == evt_queue.event_group) {
                // User pressed button
                usb_host_lib_info_t lib_info = {0};
                HID_WARN(usb_host_lib_info(&lib_info));
                if (lib_info.num_devices == 0) {
                    // End while cycle
                    break;
                } else {
                    ESP_LOGW(TAG, "To shutdown HID, remove all USB devices and try again.");
                    // Keep polling
                }
            }

            if (APP_EVENT_HID_HOST == evt_queue.event_group) {
                hid_host_device_event(evt_queue.hid_host_device.handle, evt_queue.hid_host_device.event,
                                      evt_queue.hid_host_device.arg);
            }
        }
    }

    ESP_LOGI(TAG, "HID Driver uninstall");
    HID_WARN(hid_host_uninstall());
    // Nothing may post to the queue from now on. It is not deleted: a device
    // callback in the USB task can have read the handle just before, and
    // posting to a deleted queue asserts (tanmatsu-lara 4c9d616). Leaving
    // these few bytes is the cheaper way.
    QueueHandle_t queue = hid_event_queue;
    hid_event_queue     = NULL;
    xQueueReset(queue);

    // A FreeRTOS task may not return. Falling off the end here aborts the whole firmware with
    // "Task hid_events should not return", which is a poor way to finish shutting down cleanly.
    vTaskDelete(NULL);
}

/**
 * @brief Start USB Host install and handle common USB host library events while app pin not low
 *
 * @param[in] arg  Not used
 */
static void usb_lib_task(void* arg) {
    const usb_host_config_t host_config = {
        .skip_phy_setup = false,
        .intr_flags     = ESP_INTR_FLAG_LEVEL1,
    };

    const esp_err_t installed = usb_host_install(&host_config);
    // Tell badge_hid_init() how it went: 1 installed, 2 failed.
    xTaskNotify(arg, installed == ESP_OK ? 1 : 2, eSetValueWithOverwrite);
    if (installed != ESP_OK) {
        ESP_LOGE(TAG, "usb_host_install failed: %s", esp_err_to_name(installed));
        vTaskDelete(NULL);
        return;
    }

    // The host stays up until the HID driver has been uninstalled (badge_hid_deinit()), which
    // deregisters the last client: NO_CLIENTS. ALL_FREE alone only means the last device was
    // unplugged; leaving then, and uninstalling the host while the HID client is still
    // registered, aborted the firmware on every unplug.
    bool freeing = false;
    while (true) {
        uint32_t event_flags = 0;
        usb_host_lib_handle_events(portMAX_DELAY, &event_flags);
        if (event_flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
            // Freeing the devices is not necessarily done by the time this returns: a device that
            // is still being closed leaves ESP_ERR_NOT_FINISHED behind and ALL_FREE follows once
            // it is gone.
            esp_err_t res = usb_host_device_free_all();
            if (res == ESP_ERR_NOT_FINISHED) {
                freeing = true;
                continue;  // Wait for USB_HOST_LIB_EVENT_FLAGS_ALL_FREE
            }
            if (res != ESP_OK) {
                ESP_LOGE(TAG, "usb_host_device_free_all failed: %s", esp_err_to_name(res));
                continue;
            }
            break;
        }
        if (freeing && (event_flags & USB_HOST_LIB_EVENT_FLAGS_ALL_FREE)) {
            break;
        }
    }

    ESP_LOGI(TAG, "USB shutdown");
    // Clean up USB Host
    vTaskDelay(10);  // Short delay to allow clients clean-up
    HID_WARN(usb_host_uninstall());
    vTaskDelete(NULL);
}

/**
 *
 */
esp_err_t badge_hid_init(QueueHandle_t event_queue) {
    bsp_event_queue = event_queue;
    BaseType_t task_created;

    /*
     * Create usb_lib_task to:
     * - initialize USB Host library
     */
    // Core 1: core 0 runs the game, and these tasks write the state the game reads.
    task_created = xTaskCreatePinnedToCore(usb_lib_task, "usb_events", 4096, xTaskGetCurrentTaskHandle(), 2, NULL, 1);
    assert(task_created == pdTRUE);

    // Wait for usb_lib_task to install the host. It always notifies, so this cannot hang, and
    // waiting for good means this task outlives the notify.
    if (ulTaskNotifyTake(pdTRUE, portMAX_DELAY) != 1) {
        return ESP_FAIL;
    }

    // Before the driver is installed, so a device callback that fires early has a queue to post to.
    hid_event_queue = xQueueCreate(10, sizeof(app_event_queue_t));

    /*
     * HID host driver configuration
     * - create background task for handling low level event inside the HID driver
     * - provide the device callback to get new HID Device connection event
     */
    const hid_host_driver_config_t hid_host_driver_config = {.create_background_task = true,
                                                             .task_priority          = 5,
                                                             .stack_size             = 4096,
                                                             .core_id                = 1,
                                                             .callback               = hid_host_device_callback,
                                                             .callback_arg           = NULL};

    const esp_err_t res = hid_host_install(&hid_host_driver_config);
    if (res != ESP_OK) {
        ESP_LOGE(TAG, "hid_host_install failed: %s", esp_err_to_name(res));
        return res;
    }

    task_created = xTaskCreatePinnedToCore(hid_client_task, "hid_events", 4096, NULL, 2, NULL, 1);
    assert(task_created == pdTRUE);

    ESP_LOGI(TAG, "Subsystem initialized");

    return ESP_OK;
}

esp_err_t badge_hid_deinit(void) {
    if (hid_event_queue == NULL) {
        return ESP_OK;  // Never started, or already on its way down
    }

    // Tearing the driver down is the client task's job: it is the one sitting on the queue, and
    // uninstalling from another task deadlocks against it. Ask it to stop and it hands over to the
    // USB library task, which frees the devices and uninstalls the host.
    usb_host_lib_info_t lib_info;
    esp_err_t           res = usb_host_lib_info(&lib_info);
    if (res != ESP_OK) {
        return res;
    }
    if (lib_info.num_devices != 0) {
        ESP_LOGW(TAG, "Remove all USB devices before shutting the driver down");
        return ESP_ERR_INVALID_STATE;
    }

    app_event_queue_t shutdown = {.event_group = APP_EVENT};
    if (xQueueSend(hid_event_queue, &shutdown, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}
