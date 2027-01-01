// Satisfactory CYD display - settings template.
// Copy this file to config.h in the same folder, edit the first three values
// there, then build and upload. Git ignores config.h, so your Wi-Fi password
// stays on your computer.
#pragma once

// ---- Wi-Fi (2.4 GHz only; the ESP32 cannot join 5 GHz networks) ----
#define WIFI_SSID      "YOUR_WIFI_NAME"
#define WIFI_PASSWORD  "YOUR_WIFI_PASSWORD"

// ---- Relay: the gaming PC running frm_relay.py ----
// Use the PC's local IP address (run "ipconfig" on the PC), not "localhost".
#define RELAY_HOST     "192.168.1.50"
#define RELAY_PORT     8090

// ---- Behaviour ----
#define POLL_INTERVAL_MS   2000   // how often the display asks the relay for data
#define STALE_AFTER_MS     8000   // no good reply for this long = "relay not reachable"
#define LED_ALERTS         1      // 1 = blink the red LED on a tripped fuse, train or drone alert
#define BACKLIGHT_PERCENT  100    // 10..100

// ---- Screen and touch ----
// 1 and 3 are the two landscape directions, 180 degrees apart. Use whichever
// puts the image the right way up with the USB cable on the side you want.
#define SCREEN_ROTATION    1

// Raw touch readings at the screen edges. These suit most CYD boards. If taps
// land in the wrong place, see README.md, "Touch is off".
#define TOUCH_RAW_X_MIN    200
#define TOUCH_RAW_X_MAX    3700
#define TOUCH_RAW_Y_MIN    240
#define TOUCH_RAW_Y_MAX    3800
#define TOUCH_SWAP_LEFT_RIGHT 0   // set to 1 if swiping left moves to the previous page

#define SWIPE_MIN_PX       50     // horizontal travel that counts as a swipe
#define TAP_EDGE_PX        60     // a tap this close to the left/right edge changes page
#define TAB_TOUCH_H        34     // a tap this close to the bottom edge selects the tab under it
