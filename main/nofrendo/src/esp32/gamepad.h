#pragma once

#include <stdbool.h>

// USB gamepad support through badge_hid (components/badge_hid)

typedef struct {
    bool up, down, left, right;
    bool a, b; // NES A and B
    bool select, start;
    bool menu_pressed; // the home button went down since the last read
} gamepad_buttons_t;

// Start the USB host in the background
void gamepad_start(void);

// The buttons held on the gamepad now. Returns false when no gamepad is connected.
bool gamepad_read(gamepad_buttons_t* out);
