/* wifi-ota-zephyr-display — LVGL status UI (milestone 6, iteration 1).
 *
 * Layout (480x272, RGB565, default theme, Montserrat 14):
 *
 *   wifi-ota-display v0.2.0            <- title, top-left (from main)
 *   WiFi: DOWN                          <- big verdict, red...
 *   State   DOWN/CONNECTING/ASSOC/UP       ...until DHCP makes it green
 *   SSID    QS3j
 *   IP      192.168.1.76
 *   CO2     661 ppm                       <- relay reading, colored by
 *                                          the relay's own thresholds
 *
 * Design notes for future iterations: this is the board's core UI —
 * anything the app later shows over WiFi lands in this module, as
 * new rows/screens behind the same init+update pattern. Iteration 1
 * deliberately stays flat (labels only): a wrong layout is easy to
 * fix when the human looks at the physical panel; a clever one is not.
 *
 * Thread-safety: every lv_* call here runs under lvgl_lock()/
 * lvgl_unlock() (CONFIG_LV_Z_LVGL_MUTEX) — ui_update_wifi() is
 * called from main's heartbeat thread while the LVGL workqueue
 * (CONFIG_LV_Z_RUN_LVGL_ON_WORKQUEUE) pumps lv_timer_handler().
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <lvgl.h>
#include <lvgl_zephyr.h>

#include "ui.h"
#include "wifi_state.h"

LOG_MODULE_REGISTER(ui);

/* Keep a copy of each row's text so the every-5s heartbeat only
 * touches a label when its content actually changed. */
struct ui_row {
	lv_obj_t *label;
	char text[UI_ROW_TEXT_MAX];
};

static struct {
	lv_obj_t *screen;
	lv_obj_t *status; /* big red/green verdict under the title */
	struct ui_row state;
	struct ui_row ssid;
	struct ui_row ip;
	struct ui_row co2;
} ui;

/* LVGL palette colors are compile-time constants (lv_palette_main),
 * but keep them behind small helpers for readability below. */
static lv_color_t ui_color_up(void)
{
	return lv_palette_main(LV_PALETTE_GREEN);
}

static lv_color_t ui_color_down(void)
{
	return lv_palette_main(LV_PALETTE_RED);
}

/* CO2 value color, using the relay's own thresholds (same table as
 * the sibling's README): <1000 fine, 1000-1399 poor (LUEFTEN),
 * >=1400 bad. The lower bands share green — one row must stay a
 * row, not a traffic light; the exact ppm is the detail read.
 * A stale or never-fetched reading is plain white: the value may
 * be minutes old, so it must not look authoritative. */
static lv_color_t ui_color_co2(int ppm)
{
	if (ppm < 0) {
		return lv_color_white();
	}
	if (ppm < 1000) {
		return lv_palette_main(LV_PALETTE_GREEN);
	}
	if (ppm < 1400) {
		return lv_palette_main(LV_PALETTE_AMBER);
	}
	return lv_palette_main(LV_PALETTE_RED);
}

static const char *state_str(enum app_wifi_state state)
{
	switch (state) {
	case APP_WIFI_DOWN:
		return "DOWN";
	case APP_WIFI_CONNECTING:
		return "CONNECTING";
	case APP_WIFI_ASSOCIATED:
		return "ASSOCIATED";
	case APP_WIFI_IPV4:
		return "UP";
	}
	return "?";
}

/* Set a row's text only when it changed — returns true when the
 * label was touched (so a steady-state heartbeat renders nothing). */
static bool ui_row_set(struct ui_row *row, const char *text)
{
	if (strcmp(row->text, text) == 0) {
		return false;
	}
	strncpy(row->text, text, sizeof(row->text) - 1);
	row->text[sizeof(row->text) - 1] = '\0';
	lv_label_set_text(row->label, row->text);
	return true;
}

int ui_init(const char *title)
{
	/* The LVGL workqueue thread is already pumping lv_timer_handler()
	 * (it starts in the glue's SYS_INIT) — every lv_* call here must
	 * hold the glue's mutex, same as ui_update_wifi(). */
	lvgl_lock();

	ui.screen = lv_obj_create(NULL);

	/* Top-left title: app + version, exactly what the heartbeat
	 * prints on the console. */
	lv_obj_t *title_label = lv_label_create(ui.screen);

	lv_obj_set_pos(title_label, 16, 12);
	lv_label_set_text(title_label, title);

	/* The at-a-glance verdict — mirrors the heartbeat's
	 * "wifi: UP/DOWN" in large red/green. */
	ui.status = lv_label_create(ui.screen);
	lv_obj_set_pos(ui.status, 16, 48);
	lv_label_set_text(ui.status, "WiFi: DOWN");
	lv_obj_set_style_text_color(ui.status, ui_color_down(), 0);

	/* Four rows (State / SSID / IP / CO2), name at the left edge and
	 * value in a second column so they line up. */
	struct ui_row *rows[] = { &ui.state, &ui.ssid, &ui.ip, &ui.co2 };
	static const char *const names[] = { "State", "SSID", "IP", "CO2" };

	for (size_t i = 0; i < ARRAY_SIZE(rows); i++) {
		lv_obj_t *name = lv_label_create(ui.screen);

		lv_obj_set_pos(name, 16, 120 + 32 * i);
		lv_label_set_text(name, names[i]);
		rows[i]->label = lv_label_create(ui.screen);
		lv_obj_set_pos(rows[i]->label, 120, 120 + 32 * i);
	}

	lv_screen_load(ui.screen);

	lvgl_unlock();
	return 0;
}

void ui_update_wifi(enum app_wifi_state state, const char *ssid,
		    const char *ip)
{
	/* No screen (display missing or ui_init failed) → nothing to
	 * update: main can call this unconditionally. */
	if (ui.screen == NULL) {
		return;
	}

	/* Build the big status line and pick its color in one place. */
	char status[UI_ROW_TEXT_MAX];
	bool up = state == APP_WIFI_IPV4;

	snprintf(status, sizeof(status), "WiFi: %s", state_str(state));

	lvgl_lock();
	if (strcmp(lv_label_get_text(ui.status), status) != 0) {
		lv_label_set_text(ui.status, status);
		lv_obj_set_style_text_color(
			ui.status,
			up ? ui_color_up() : ui_color_down(), 0);
	}
	ui_row_set(&ui.state, state_str(state));
	ui_row_set(&ui.ssid, ssid);
	ui_row_set(&ui.ip, ip);
	lvgl_unlock();
}

void ui_update_co2(int ppm, bool stale)
{
	/* No screen (display missing or ui_init failed) → nothing to
	 * update: main can call this unconditionally. */
	if (ui.screen == NULL) {
		return;
	}

	char text[UI_ROW_TEXT_MAX];

	if (ppm < 0) {
		/* no successful fetch yet */
		strncpy(text, "--", sizeof(text));
	} else {
		snprintf(text, sizeof(text), "%d ppm%s", ppm,
			 stale ? " (stale)" : "");
	}

	/* Same pattern as the wifi rows: touch the label only when
	 * the text or color actually changed. */
	lvgl_lock();
	if (ui_row_set(&ui.co2, text)) {
		lv_obj_set_style_text_color(ui.co2.label,
					    stale ? lv_color_white()
						  : ui_color_co2(ppm),
					    0);
	}
	lvgl_unlock();
}
