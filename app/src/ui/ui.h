/* wifi-ota-zephyr-display — LVGL status UI (milestone 6, iteration 1).
 *
 * A small module around the LVGL screen so main.c never talks to
 * LVGL directly: main wires its wifi state machine in with two calls
 * and stays free of widget code. The UI owns the screen layout and
 * the text-refresh policy (labels only update when their text
 * actually changed, so the heartbeat can call ui_update_wifi()
 * unconditionally).
 *
 * Thread-safety: ui_init() and ui_update_wifi() both take lvgl_lock()
 * (CONFIG_LV_Z_LVGL_MUTEX) — they can be called from any thread, and
 * ui_update_wifi() IS called from the main heartbeat thread while
 * CONFIG_LV_Z_RUN_LVGL_ON_WORKQUEUE pumps lv_timer_handler() from
 * the LVGL workqueue thread.
 */

#ifndef APP_UI_H_
#define APP_UI_H_

#include <stdbool.h>

#include "wifi_state.h"

/* Longest text stored in one UI row (label text copy + status line).
 * 32 comfortably holds "CONNECTING", an SSID and an IPv4 string;
 * longer values are truncated, not overflown. */
#define UI_ROW_TEXT_MAX 32

/**
 * @brief Create the LVGL status screen and make it the active screen.
 *
 * Must be called after LVGL is up (CONFIG_LV_Z_AUTO_INIT initializes
 * the glue at APPLICATION init level, before main runs). Turn the
 * panel backlight on: the LTDC driver gates it behind
 * display_blanking_off() and nothing else in the app calls that.
 *
 * @param title title line (app name + version, same string the
 *              heartbeat prints)
 *
 * @return 0 on success, negative errno code on failure
 */
int ui_init(const char *title);

/**
 * @brief Push the current wifi link state to the screen.
 *
 * Called from the heartbeat — once per beat is cheap: every label is
 * guarded by strcmp, so an unchanged state renders nothing.
 *
 * @param state link state from main's state machine
 * @param ssid the SSID being joined (never NULL)
 * @param ip IPv4 string ("x.x.x.x"), or "-" when there is no lease
 */
void ui_update_wifi(enum app_wifi_state state, const char *ssid,
		    const char *ip);

/**
 * @brief Push the latest CO2 reading to its row on the screen.
 *
 * Called from the heartbeat with the co2 module's snapshot — once
 * per beat is cheap: the row is guarded by strcmp like the wifi
 * rows, and the color only moves with the text.
 *
 * Never silently lies: a failed fetch keeps the last value and the
 * caller passes stale=true, which appends " (stale)" and drops the
 * threshold color for plain white (the value may be minutes old).
 *
 * @param ppm last good reading from the relay, or negative when no
 *            fetch has ever succeeded (the row shows "--")
 * @param stale the reading is not fresh (fetch failed or the relay
 *              flagged its cached value stale)
 */
void ui_update_co2(int ppm, bool stale);

#endif /* APP_UI_H_ */
