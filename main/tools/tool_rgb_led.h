#pragma once
#include "esp_err.h"
#include <stddef.h>
#define HOME_OWNER "9244820309"  // replace with your own private Telegram chat ID
#define HOME_RGB 48     // check schematic, some boards use 38
#define HOME_INPUTS 0   // 1 buttons, 2 buttons and LDR/PIR
#define HOME_FAN 0      // 1 only after verifying driver and supply
#define HOME_DARK 1     // set to 0 if DO is LOW when dark
void tool_rgb_led_init(void);
esp_err_t tool_rgb_set_color_execute(const char *,char *,size_t);
esp_err_t home_execute(const char *,char *,size_t);
