#pragma once

#include <stdbool.h>
#include <stdint.h>

// Settings kept in NVS, so that they survive a restart

int  settings_get_int(const char* key, int default_value);
void settings_set_int(const char* key, int value);

// The region chosen in the menu for a ROM, or default_pal if none was chosen
bool settings_get_region(const char* rom_filename, bool default_pal);
void settings_set_region(const char* rom_filename, bool pal);
