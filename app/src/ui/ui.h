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
 * @brief Append a notification message and flip to the messages page.
 *
 * Called by the notification server thread for each accepted
 * POST /msg body (already trimmed + NUL-terminated by the server).
 * Shows the messages page with the new bubble scrolled into view;
 * past UI_MSG_MAX bubbles the oldest is dropped. Dropping the last
 * bubble (its x) returns to the status page.
 *
 * @param text the message text (server already bounded it)
 * @param timeout_s lifetime in seconds; <0 or 0 = persists until
 *        dropped with x (the default), >0 = vanishes on its own
 *        exactly as if x was pressed after that long
 */
void ui_notify_message(const char *text, long timeout_s);

/**
 * @brief Show the last drained /img body fullscreen, above both
 * pages.
 *
 * Called by the notification server thread after a POST /img body
 * (exactly IMG_BYTES of RGB565) has fully drained into img_buf.
 * Builds the overlay lazily on the first call; later calls just
 * repaint it. The overlay stays foreground until:
 *   - its x is touched (reveals whichever page is current),
 *   - the next /msg arrives (flips to the messages page), or
 *   - its lifetime elapses (see timeout_s).
 *
 * @param timeout_s lifetime in seconds; <0 or 0 = stays until
 *        dropped (the default), >0 = behaves like x after that long
 *
 * Thread-safe like ui_notify_message (lvgl_lock internally).
 */
void ui_notify_image(long timeout_s);

#endif /* APP_UI_H_ */
