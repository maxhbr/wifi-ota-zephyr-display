/* wifi-ota-zephyr-display — LVGL UI: status page + notifications
 * (milestones 6 + 7).
 *
 * One screen, two pages stacked on it (toggle LV_OBJ_FLAG_HIDDEN —
 * no lv_screen_load juggling with the glue):
 *
 * status page (default; also whenever no notification is showing):
 *
 *   wifi-ota-display v0.3.0            <- title, top-left (from main)
 *   WiFi: DOWN                          <- big verdict, red...
 *   State   DOWN/CONNECTING/ASSOC/UP       ...until DHCP makes it green
 *   SSID    QS3j
 *   IP      192.168.1.76
 *
 *   The board must advertise where to POST: before the first
 *   message arrives this page IS the display, so the sender can
 *   read the IP off the panel.
 *
 * messages page (milestone 7.3):
 *
 *   QS3j 192.168.1.76            <- compact header strip (wifi+ip)
 *   +-------------------------------+
 *   | bubble            (x)        | <- scrollable flex column; new
 *   | bubble            (x)        |    messages at the bottom,
 *   +-------------------------------+    each with an x to drop it
 *
 *   Dropping the last bubble returns to the status page.
 *   A fullscreen image overlay (7.4) will sit on top of both and
 *   return to whichever page was active.
 *
 * Design note: keep the layouts dumb. A wrong layout is easy to fix
 * when a human looks at the physical panel; a clever one is not.
 *
 * Thread-safety: every lv_* call here runs under lvgl_lock()/
 * lvgl_unlock() (CONFIG_LV_Z_LVGL_MUTEX) — ui_update_wifi() is
 * called from main's heartbeat thread, ui_notify_message() from the
 * notification server thread, while the LVGL workqueue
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
	lv_obj_t *status_page;
	lv_obj_t *messages_page;
	lv_obj_t *status; /* big red/green verdict under the title */
	struct ui_row state;
	struct ui_row ssid;
	struct ui_row ip;
	/* messages page */
	lv_obj_t *msg_header; /* "QS3j 192.168.1.76" compact strip */
	lv_obj_t *msg_list;   /* scrollable flex column of bubbles */
	uint16_t bubble_count;
} ui;

/* Cap so a chatty sender cannot exhaust the LVGL heap: past this,
 * the OLDEST bubble is dropped when a new one arrives. 20 bubbles
 * of a few lines each is far beyond what fits the 272 px viewport
 * anyway; scrolling older ones up stays useful up to this bound. */
#define UI_MSG_MAX 20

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

/* Show one of the two pages. Both live on ui.screen; hiding the
 * other one each time keeps lv_screen_load() out of the picture
 * (the glue loads the screen once at init). */
static void ui_show_page(lv_obj_t *page)
{
	bool status = page == ui.status_page;

	lv_obj_add_flag(status ? ui.messages_page : ui.status_page,
			LV_OBJ_FLAG_HIDDEN);
	lv_obj_clear_flag(page, LV_OBJ_FLAG_HIDDEN);
}

/* "x" clicked on a bubble: drop it. When that was the last one,
 * return to the status page (the board advertises its IP again).
 * Runs on the LVGL workqueue thread — no lvgl_lock needed inside
 * a callback, the glue holds it around input processing. */
static void bubble_x_cb(lv_event_t *e)
{
	/* the bubble container arrives as user_data — no parent walk
	 * that could break if the widget tree changes */
	lv_obj_t *bubble = lv_event_get_user_data(e);

	/* delete from within the deleted object's own event tree must
	 * go through the async variant (LVGL v9 rule) */
	lv_obj_delete_async(bubble);
	ui.bubble_count--;

	if (ui.bubble_count == 0) {
		ui_show_page(ui.status_page);
	}
}

int ui_init(const char *title)
{
	/* The LVGL workqueue thread is already pumping lv_timer_handler()
	 * (it starts in the glue's SYS_INIT) — every lv_* call here must
	 * hold the glue's mutex, same as ui_update_wifi(). */
	lvgl_lock();

	ui.screen = lv_obj_create(NULL);

	ui.status_page = lv_obj_create(ui.screen);
	lv_obj_set_size(ui.status_page, 480, 272);
	lv_obj_center(ui.status_page);
	lv_obj_clear_flag(ui.status_page, LV_OBJ_FLAG_SCROLLABLE);

	/* Top-left title: app + version, exactly what the heartbeat
	 * prints on the console. */
	lv_obj_t *title_label = lv_label_create(ui.status_page);

	lv_obj_set_pos(title_label, 16, 12);
	lv_label_set_text(title_label, title);

	/* The at-a-glance verdict — mirrors the heartbeat's
	 * "wifi: UP/DOWN" in large red/green. */
	ui.status = lv_label_create(ui.status_page);
	lv_obj_set_pos(ui.status, 16, 48);
	lv_label_set_text(ui.status, "WiFi: DOWN");
	lv_obj_set_style_text_color(ui.status, ui_color_down(), 0);

	/* Three rows (State / SSID / IP), name at the left edge and
	 * value in a second column so they line up. */
	struct ui_row *rows[] = { &ui.state, &ui.ssid, &ui.ip };
	static const char *const names[] = { "State", "SSID", "IP" };

	for (size_t i = 0; i < ARRAY_SIZE(rows); i++) {
		lv_obj_t *name = lv_label_create(ui.status_page);

		lv_obj_set_pos(name, 16, 120 + 32 * i);
		lv_label_set_text(name, names[i]);
		rows[i]->label = lv_label_create(ui.status_page);
		lv_obj_set_pos(rows[i]->label, 120, 120 + 32 * i);
		lv_label_set_text(rows[i]->label, "-");
	}

	/* --- messages page (milestone 7.3) --- */
	ui.messages_page = lv_obj_create(ui.screen);
	lv_obj_set_size(ui.messages_page, 480, 272);
	lv_obj_center(ui.messages_page);
	lv_obj_clear_flag(ui.messages_page, LV_OBJ_FLAG_SCROLLABLE);

	/* compact header strip: ssid + ip, the two facts a sender needs
	 * to keep pushing while the messages are up */
	ui.msg_header = lv_label_create(ui.messages_page);
	lv_obj_set_pos(ui.msg_header, 12, 6);
	lv_label_set_text(ui.msg_header, "-");

	/* the scrollable bubble column */
	ui.msg_list = lv_obj_create(ui.messages_page);
	lv_obj_set_pos(ui.msg_list, 0, 28);
	lv_obj_set_size(ui.msg_list, 480, 272 - 28);
	lv_obj_set_flex_flow(ui.msg_list, LV_FLEX_FLOW_COLUMN);
	/* left-aligned, top-to-bottom, new bubbles appear at the end */
	lv_obj_set_flex_align(ui.msg_list, LV_FLEX_ALIGN_START,
			      LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
	lv_obj_add_flag(ui.msg_list, LV_OBJ_FLAG_SCROLLABLE);
	lv_obj_set_scroll_dir(ui.msg_list, LV_DIR_VER);
	lv_obj_set_scrollbar_mode(ui.msg_list, LV_SCROLLBAR_MODE_AUTO);

	/* start on the status page; ui_notify_message flips over */
	ui_show_page(ui.status_page);

	lv_screen_load(ui.screen);

	lvgl_unlock();
	return 0;
}

void ui_notify_message(const char *text)
{
	/* No screen (display missing or ui_init failed) → nothing to
	 * show; the server logs the message either way. */
	if (ui.screen == NULL) {
		return;
	}

	lvgl_lock();

	/* Fail soft: a widget create returning NULL (heap exhausted)
	 * must degrade to "no new bubble", never crash the caller — the
	 * notification server thread holds the HTTP connection open,
	 * and LVGL's own assert on malloc failure aborts the LVGL
	 * workqueue WITH lvgl_lock held, wedging every future caller
	 * (observed live in the M7.3 bench). Check each create, unwind
	 * the partial bubble, and carry on with what exists. */
	lv_obj_t *bubble = lv_obj_create(ui.msg_list);

	if (bubble == NULL) {
		goto out;
	}
	lv_obj_set_width(bubble, 464);
	lv_obj_set_height(bubble, LV_SIZE_CONTENT);
	lv_obj_set_style_pad_all(bubble, 8, 0);
	lv_obj_clear_flag(bubble, LV_OBJ_FLAG_SCROLLABLE);

	lv_obj_t *label = lv_label_create(bubble);

	if (label == NULL) {
		lv_obj_delete(bubble);
		goto out;
	}
	lv_obj_set_pos(label, 0, 0);
	lv_label_set_text(label, text);
	lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(label, 416);

	/* the x: small button in the bubble's top-right corner */
	lv_obj_t *x = lv_button_create(bubble);

	if (x == NULL) {
		/* a bubble without an x is still a valid message */
		LOG_WRN("x button alloc failed — bubble without drop");
	} else {
		lv_obj_set_pos(x, 424, 0);
		lv_obj_set_size(x, 40, 32);
		lv_obj_add_event_cb(x, bubble_x_cb, LV_EVENT_CLICKED, bubble);
		lv_obj_t *x_label = lv_label_create(x);

		if (x_label != NULL) {
			lv_label_set_text(x_label, "x");
			lv_obj_center(x_label);
		}
	}

	/* trim at the cap AFTER adding: drop the OLDEST bubble */
	while (ui.bubble_count >= UI_MSG_MAX) {
		lv_obj_delete(lv_obj_get_child(ui.msg_list, 0));
		ui.bubble_count--;
	}
	ui.bubble_count++;

	ui_show_page(ui.messages_page);

	/* bring the fresh bubble into view (bottom of the column) */
	lv_obj_scroll_to_view(bubble, LV_ANIM_OFF);

out:
	lvgl_unlock();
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

	/* the messages page keeps a compact strip with the same facts
	 * (a sender mid-session still sees where it is pushing) */
	if (ui.msg_header != NULL) {
		char strip[UI_ROW_TEXT_MAX];

		snprintf(strip, sizeof(strip), "%s  %s", ssid, ip);
		if (strcmp(lv_label_get_text(ui.msg_header), strip) != 0) {
			lv_label_set_text(ui.msg_header, strip);
		}
	}
	lvgl_unlock();
}
