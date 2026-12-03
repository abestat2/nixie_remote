/* UI for the Atom S3. One button:
 *   short press = next / toggle        long press (0.6 s) = select / open menu
 *
 * Which screen shows is mostly decided by the link: searching, offering a clock to
 * pair, then (once the clock answers) the provisioning QR code while the clock waits
 * for the phone app, and a status screen afterwards. A long press on the status or
 * QR screen opens the menu (time format, time zone, console, re-provision, forget).
 */
#include "ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "bsp/m5_atom_s3.h"
#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_ops.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"

#include "link.h"

#define LONG_PRESS_MS   600
#define POLL_MS         30
#define CONSOLE_KEEP    900             /* characters of log kept for the console screen */

typedef enum {
    M_AUTO,                 /* the screen follows the link / clock state */
    M_MENU,
    M_TZ,
    M_CONSOLE,
    M_CONFIRM_REPROV,
    M_CONFIRM_FORGET,
} ui_mode_t;

typedef enum { EV_NONE, EV_SHORT, EV_LONG } ev_t;

static const struct {
    const char *name;
    const char *posix;
} TZ_PRESETS[] = {
    {"Honolulu",    "HST10"},
    {"Anchorage",   "AKST9AKDT,M3.2.0,M11.1.0"},
    {"Los Angeles", "PST8PDT,M3.2.0,M11.1.0"},
    {"Denver",      "MST7MDT,M3.2.0,M11.1.0"},
    {"Phoenix",     "MST7"},
    {"Chicago",     "CST6CDT,M3.2.0,M11.1.0"},
    {"New York",    "EST5EDT,M3.2.0,M11.1.0"},
    {"Halifax",     "AST4ADT,M3.2.0,M11.1.0"},
    {"UTC",         "UTC0"},
    {"London",      "GMT0BST,M3.5.0/1,M10.5.0"},
    {"Paris/Berlin", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Tokyo",       "JST-9"},
    {"Sydney",      "AEST-10AEDT,M10.1.0,M4.1.0/3"},
};
#define TZ_COUNT (sizeof(TZ_PRESETS) / sizeof(TZ_PRESETS[0]))

enum { MENU_FMT, MENU_TZ, MENU_CONSOLE, MENU_REPROV, MENU_FORGET, MENU_BACK, MENU_COUNT };

/* LVGL objects */
static lv_obj_t *title, *body, *big, *hint, *qr, *con_box, *con_label;

/* UI state */
static ui_mode_t mode = M_AUTO;
static int cursor;                  /* menu / tz selection */
static int page;                    /* status page, or QR vs. text */
static char shown_qr[NP_MAX_QR_LEN];
static char con_text[CONSOLE_KEEP + 200];
static size_t con_len;
static char applied_tz[NP_TZ_LEN];
static uint32_t seen_acks;
static int64_t ack_shown_until_us;
static char ack_msg[24];

/* ---------- button ---------- */

static ev_t read_button(void)
{
    static bool down;
    static bool long_sent;
    static int64_t since_us;

    const bool pressed = gpio_get_level(BSP_BUTTON_PRESS_IO) == 0;
    const int64_t now = esp_timer_get_time();
    ev_t ev = EV_NONE;

    if (pressed && !down) {
        down = true;
        long_sent = false;
        since_us = now;
    } else if (pressed && down && !long_sent && now - since_us >= LONG_PRESS_MS * 1000LL) {
        long_sent = true;
        ev = EV_LONG;
    } else if (!pressed && down) {
        down = false;
        if (!long_sent && now - since_us >= 30 * 1000LL) {
            ev = EV_SHORT;
        }
    }
    return ev;
}

/* ---------- small helpers ---------- */

/* Pulls "key":"value" out of the flat JSON the QR carries. */
static bool json_field(const char *json, const char *key, char *out, size_t out_len)
{
    char pat[24];
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const char *p = strstr(json, pat);
    if (!p) {
        return false;
    }
    p += strlen(pat);
    const char *end = strchr(p, '"');
    if (!end) {
        return false;
    }
    size_t n = end - p;
    if (n >= out_len) {
        n = out_len - 1;
    }
    memcpy(out, p, n);
    out[n] = '\0';
    return true;
}

static const char *state_text(uint8_t st)
{
    switch (st) {
    case NP_ST_PROVISIONING: return "Waiting for phone";
    case NP_ST_CONNECTING:   return "Joining Wi-Fi";
    case NP_ST_SYNCING:      return "Getting the time";
    case NP_ST_RUNNING:      return "Showing the time";
    default:                 return "?";
    }
}

static void note_acks(const link_snapshot_t *s)
{
    if (s->ack_count != seen_acks) {
        seen_acks = s->ack_count;
        snprintf(ack_msg, sizeof(ack_msg), s->ack_result == NP_RES_OK ? "Clock: done" : "Clock: error %u", s->ack_result);
        ack_shown_until_us = esp_timer_get_time() + 2500 * 1000LL;
    }
}

static const char *hint_or_ack(const char *normal)
{
    return esp_timer_get_time() < ack_shown_until_us ? ack_msg : normal;
}

/* ---------- drawing (call with the LVGL lock held) ---------- */

static void show(const char *t, const char *b, const char *h)
{
    lv_obj_set_hidden(qr, true);
    lv_obj_set_hidden(big, true);
    lv_obj_set_hidden(con_box, true);
    lv_obj_set_hidden(title, false);
    lv_obj_set_hidden(body, false);
    lv_obj_set_hidden(hint, false);
    lv_label_set_text(title, t);
    lv_label_set_text(body, b);
    lv_label_set_text(hint, h);
    lv_obj_set_y(body, 18);
}

static void show_qr(const char *text)
{
    lv_obj_set_hidden(title, true);
    lv_obj_set_hidden(body, true);
    lv_obj_set_hidden(big, true);
    lv_obj_set_hidden(hint, true);
    lv_obj_set_hidden(con_box, true);
    lv_obj_set_hidden(qr, false);
    if (strcmp(shown_qr, text) != 0) {
        lv_qrcode_update(qr, text, strlen(text));
        strlcpy(shown_qr, text, sizeof(shown_qr));
    }
}

static void set_local_tz(const char *tz)
{
    if (strcmp(applied_tz, tz) != 0) {
        setenv("TZ", tz, 1);
        tzset();
        strlcpy(applied_tz, tz, sizeof(applied_tz));
    }
}

static void draw_status(const link_snapshot_t *s)
{
    const np_status_t *st = &s->status;
    char line[160];
    char timebuf[16] = "--:--:--";
    char ampm[4] = "";

    if (st->epoch) {
        set_local_tz(st->tz);
        const time_t t = (time_t)s->epoch_at_rx + (esp_timer_get_time() - s->rx_us) / 1000000;
        struct tm tm;
        localtime_r(&t, &tm);
        if (st->time_fmt == NP_FMT_12H) {
            const int h = tm.tm_hour % 12 == 0 ? 12 : tm.tm_hour % 12;
            snprintf(timebuf, sizeof(timebuf), "%d:%02d:%02d", h, tm.tm_min, tm.tm_sec);
            strcpy(ampm, tm.tm_hour >= 12 ? "PM" : "AM");
        } else {
            strftime(timebuf, sizeof(timebuf), "%H:%M:%S", &tm);
        }
    }

    if (page == 0) {
        show("Nixie clock", "", hint_or_ack("short: more  long: menu"));
        lv_obj_set_hidden(big, false);
        lv_label_set_text(big, timebuf);
        snprintf(line, sizeof(line), "%s %s\n%s\nWi-Fi ch %u  %d dBm",
                 st->time_fmt == NP_FMT_12H ? "12h" : "24h", ampm,
                 state_text(st->state), st->channel, st->rssi);
        lv_obj_set_y(body, 50);
        lv_label_set_text(body, line);
    } else {
        const uint32_t up = st->uptime_s;
        snprintf(line, sizeof(line), "Up %lud %02lu:%02lu:%02lu\nHeap %lu KB\nLink ch %u\nTZ %s",
                 (unsigned long)(up / 86400), (unsigned long)(up / 3600 % 24),
                 (unsigned long)(up / 60 % 60), (unsigned long)(up % 60),
                 (unsigned long)(st->free_heap / 1024), s->channel, st->tz);
        show("Details", line, hint_or_ack("short: back  long: menu"));
    }
}

static void draw_provisioning(const link_snapshot_t *s)
{
    if (page == 0) {
        show_qr(s->qr);
        return;
    }
    char name[NP_NAME_LEN] = "?", user[24] = "", pop[24] = "?", line[120];
    json_field(s->qr, "name", name, sizeof(name));
    json_field(s->qr, "username", user, sizeof(user));
    json_field(s->qr, "pop", pop, sizeof(pop));
    snprintf(line, sizeof(line), "Device\n%s\n%s%s%sPoP\n%s", name,
             user[0] ? "User " : "", user, user[0] ? "\n" : "", pop);
    show("Set up Wi-Fi", line, "short: QR  long: menu");
}

static void draw_menu(const link_snapshot_t *s)
{
    char items[MENU_COUNT][32];
    snprintf(items[MENU_FMT], sizeof(items[0]), "Time format: %s", s->status.time_fmt == NP_FMT_12H ? "12h" : "24h");
    snprintf(items[MENU_TZ], sizeof(items[0]), "Time zone");
    snprintf(items[MENU_CONSOLE], sizeof(items[0]), "Console");
    snprintf(items[MENU_REPROV], sizeof(items[0]), "Re-provision");
    snprintf(items[MENU_FORGET], sizeof(items[0]), "Forget clock");
    snprintf(items[MENU_BACK], sizeof(items[0]), "Back");

    char text[MENU_COUNT * 36];
    text[0] = '\0';
    for (int i = 0; i < MENU_COUNT; i++) {
        char row[40];
        snprintf(row, sizeof(row), "%s %s\n", i == cursor ? ">" : " ", items[i]);
        strlcat(text, row, sizeof(text));
    }
    show("Menu", text, hint_or_ack("short: next  long: select"));
}

static void draw_tz(const link_snapshot_t *s)
{
    const int total = TZ_COUNT + 1;         /* + Back */
    const int rows = 6;     /* 14 px per line from y=16: stays clear of the hint line at the bottom */
    int first = cursor - rows / 2;
    if (first < 0) {
        first = 0;
    }
    if (first > total - rows) {
        first = total - rows > 0 ? total - rows : 0;
    }
    char text[8 * 28];
    text[0] = '\0';
    for (int i = first; i < total && i < first + rows; i++) {
        char row[32];
        if (i == (int)TZ_COUNT) {
            snprintf(row, sizeof(row), "%s Back\n", i == cursor ? ">" : " ");
        } else {
            const bool active = strcmp(s->status.tz, TZ_PRESETS[i].posix) == 0;
            snprintf(row, sizeof(row), "%s%s%s\n", i == cursor ? ">" : " ", active ? "*" : " ", TZ_PRESETS[i].name);
        }
        strlcat(text, row, sizeof(text));
    }
    show("Time zone", text, hint_or_ack("short: next  long: set"));
    lv_obj_set_y(body, 16);
}

static void draw_console(void)
{
    char chunk[128];
    size_t n;
    while ((n = link_console_read(chunk, sizeof(chunk))) > 0) {
        if (con_len + n >= sizeof(con_text)) {
            const size_t drop = con_len + n - CONSOLE_KEEP;
            memmove(con_text, con_text + drop, con_len > drop ? con_len - drop : 0);
            con_len = con_len > drop ? con_len - drop : 0;
        }
        memcpy(con_text + con_len, chunk, n);
        con_len += n;
    }
    con_text[con_len] = '\0';

    lv_obj_set_hidden(qr, true);
    lv_obj_set_hidden(big, true);
    lv_obj_set_hidden(title, true);
    lv_obj_set_hidden(body, true);
    lv_obj_set_hidden(con_box, false);
    lv_obj_set_hidden(hint, false);
    lv_label_set_text(con_label, con_len ? con_text : "(waiting for log output)");
    lv_obj_update_layout(con_box);
    lv_obj_scroll_to_y(con_box, LV_COORD_MAX, LV_ANIM_OFF);
    lv_label_set_text(hint, "short: clear  long: exit");
}

/* ---------- logic ---------- */

static void step(ev_t ev)
{
    link_snapshot_t s;
    link_get(&s);
    note_acks(&s);

    if (s.state != LINK_UP && mode != M_CONFIRM_FORGET) {
        if (mode == M_CONSOLE) {
            link_set_console(false);
        }
        mode = M_AUTO;
    }

    switch (s.state) {
    case LINK_SEARCHING: {
        char b[96];
        snprintf(b, sizeof(b), "Looking for a clock...\n\nKeep it powered\nand nearby.\n\nch %u", s.channel);
        show("Nixie remote", b, "");
        return;
    }
    case LINK_OFFER: {
        if (ev == EV_SHORT) {
            link_pair();
        }
        char b[64];
        snprintf(b, sizeof(b), "Found a clock:\n%s\n\nPair with it?", s.offer_name);
        show("Pairing", b, "short: yes");
        return;
    }
    case LINK_PAIRING:
        show("Pairing", "Pairing...", "");
        return;
    case LINK_WAITING:
        if (mode == M_AUTO && ev == EV_LONG) {
            mode = M_CONFIRM_FORGET;
        }
        break;
    case LINK_UP:
        break;
    }

    /* paired from here on */
    switch (mode) {
    case M_AUTO:
        if (s.state == LINK_WAITING) {
            char b[64];
            snprintf(b, sizeof(b), "Searching for the\nclock on ch %u...\n\nIs it powered?", s.channel);
            show("Paired", b, "long: forget clock");
            return;
        }
        if (ev == EV_LONG) {
            mode = M_MENU;
            cursor = 0;
            break;
        }
        if (ev == EV_SHORT) {
            page ^= 1;
        }
        if (s.status.state == NP_ST_PROVISIONING && s.qr[0]) {
            draw_provisioning(&s);
        } else {
            shown_qr[0] = '\0';
            draw_status(&s);
        }
        return;

    case M_MENU:
        if (ev == EV_SHORT) {
            cursor = (cursor + 1) % MENU_COUNT;
        } else if (ev == EV_LONG) {
            switch (cursor) {
            case MENU_FMT: {
                const uint8_t fmt = s.status.time_fmt == NP_FMT_12H ? NP_FMT_24H : NP_FMT_12H;
                link_send_cmd(NP_CMD_SET_TIME_FMT, &fmt, 1);
                break;
            }
            case MENU_TZ:
                mode = M_TZ;
                cursor = 0;
                break;
            case MENU_CONSOLE:
                mode = M_CONSOLE;
                con_len = 0;
                link_set_console(true);
                break;
            case MENU_REPROV:
                mode = M_CONFIRM_REPROV;
                break;
            case MENU_FORGET:
                mode = M_CONFIRM_FORGET;
                break;
            default:
                mode = M_AUTO;
                page = 0;
                break;
            }
        }
        if (mode == M_MENU) {
            draw_menu(&s);
            return;
        }
        break;

    case M_TZ:
        if (ev == EV_SHORT) {
            cursor = (cursor + 1) % (TZ_COUNT + 1);
        } else if (ev == EV_LONG) {
            if (cursor < (int)TZ_COUNT) {
                link_send_cmd(NP_CMD_SET_TZ, TZ_PRESETS[cursor].posix, strlen(TZ_PRESETS[cursor].posix));
            }
            mode = M_MENU;
            cursor = MENU_TZ;
            draw_menu(&s);
            return;
        }
        draw_tz(&s);
        return;

    case M_CONSOLE:
        if (ev == EV_LONG) {
            link_set_console(false);
            mode = M_MENU;
            cursor = MENU_CONSOLE;
            draw_menu(&s);
            return;
        }
        if (ev == EV_SHORT) {
            con_len = 0;
        }
        draw_console();
        return;

    case M_CONFIRM_REPROV:
        if (ev == EV_LONG) {
            link_send_cmd(NP_CMD_REPROVISION, NULL, 0);
            mode = M_AUTO;
            page = 0;
        } else if (ev == EV_SHORT) {
            mode = M_MENU;
            cursor = MENU_REPROV;
        } else {
            show("Re-provision?", "Erases the clock's\nWi-Fi settings and\nrestarts it so you\ncan set it up again.", "long: yes  short: no");
            return;
        }
        break;

    case M_CONFIRM_FORGET:
        if (ev == EV_LONG) {
            link_unpair();
            mode = M_AUTO;
            page = 0;
        } else if (ev == EV_SHORT) {
            mode = M_AUTO;
        } else {
            show("Forget clock?", "This Atom will stop\ncontrolling it and\nlook for a new clock\nto pair with.", "long: yes  short: no");
            return;
        }
        break;
    }
}

static void ui_task(void *arg)
{
    for (;;) {
        const ev_t ev = read_button();
        if (bsp_display_lock(0)) {
            step(ev);
            bsp_display_unlock();
        }
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
}

/* Same start-up as bsp_display_start(), plus one step the board package lacks: it
 * drives the AtomS3's panel with a GC9A01 driver, and the panel's RAM is larger than
 * the 128x128 area LVGL draws. Whatever was in the rest of the RAM at power-up shows
 * as random coloured pixels along the edges, so blank all of it before turning the
 * display on. */
#define PANEL_RAM_W     132
#define PANEL_RAM_H     162
#define CLEAR_STRIP     18

static void clear_panel_ram(esp_lcd_panel_handle_t panel)
{
    uint16_t *zeros = heap_caps_calloc(PANEL_RAM_W * CLEAR_STRIP, sizeof(uint16_t), MALLOC_CAP_DMA);
    if (!zeros) {
        return;
    }
    for (int y = 0; y < PANEL_RAM_H; y += CLEAR_STRIP) {
        const int y_end = y + CLEAR_STRIP > PANEL_RAM_H ? PANEL_RAM_H : y + CLEAR_STRIP;
        esp_lcd_panel_draw_bitmap(panel, 0, y, PANEL_RAM_W, y_end, zeros);
    }
    vTaskDelay(pdMS_TO_TICKS(100));     /* let the queued transfers finish before freeing */
    heap_caps_free(zeros);
}

static lv_display_t *display_start(void)
{
    const lvgl_port_cfg_t port_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    ESP_ERROR_CHECK(lvgl_port_init(&port_cfg));
    ESP_ERROR_CHECK(bsp_display_brightness_init());

    esp_lcd_panel_io_handle_t io = NULL;
    esp_lcd_panel_handle_t panel = NULL;
    const bsp_display_config_t bsp_cfg = {
        .max_transfer_sz = BSP_LCD_DRAW_BUFF_SIZE * sizeof(uint16_t),
    };
    ESP_ERROR_CHECK(bsp_display_new(&bsp_cfg, &panel, &io));

    clear_panel_ram(panel);
    esp_lcd_panel_disp_on_off(panel, true);

    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = io,
        .panel_handle = panel,
        .buffer_size = BSP_LCD_DRAW_BUFF_SIZE,
        .double_buffer = BSP_LCD_DRAW_BUFF_DOUBLE,
        .hres = BSP_LCD_H_RES,
        .vres = BSP_LCD_V_RES,
        .monochrome = false,
        /* must match the esp_lcd mirror settings bsp_display_new() applied */
        .rotation = {
            .swap_xy = false,
            .mirror_x = true,
            .mirror_y = true,
        },
        .flags = {
            .buff_dma = true,
            .buff_spiram = false,
            .swap_bytes = BSP_LCD_BIGENDIAN ? true : false,
            /* rotate in software: the panel's 128x128 window sits at an offset inside its
             * larger RAM, so hardware swap_xy would put the image in the wrong place */
            .sw_rotate = true,
        },
    };
    return lvgl_port_add_disp(&disp_cfg);
}

void ui_start(void)
{
    const gpio_config_t btn = {
        .pin_bit_mask = 1ULL << BSP_BUTTON_PRESS_IO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&btn));

    lv_display_t *disp = display_start();
    ESP_ERROR_CHECK(disp ? ESP_OK : ESP_FAIL);
    /* rotate the image 90 degrees counter-clockwise (LVGL's 90 is clockwise, so use 270) */
    lv_display_set_rotation(disp, LV_DISPLAY_ROTATION_90);

    bsp_display_lock(0);
    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_black(), 0);
    lv_obj_set_style_text_color(scr, lv_color_white(), 0);
    lv_obj_set_scrollable(scr, false);

    title = lv_label_create(scr);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(title, lv_color_make(0xff, 0x9a, 0x30), 0);    /* nixie orange */
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 2, 2);

    body = lv_label_create(scr);
    lv_obj_set_style_text_font(body, &lv_font_montserrat_12, 0);
    lv_obj_set_width(body, 124);
    lv_label_set_long_mode(body, LV_LABEL_LONG_WRAP);
    lv_obj_set_pos(body, 2, 18);

    big = lv_label_create(scr);
    lv_obj_set_style_text_font(big, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(big, lv_color_make(0xff, 0x9a, 0x30), 0);
    lv_obj_align(big, LV_ALIGN_TOP_MID, 0, 20);

    hint = lv_label_create(scr);
    lv_obj_set_style_text_font(hint, &lv_font_montserrat_10, 0);
    lv_obj_set_style_text_color(hint, lv_color_make(0x90, 0x90, 0x90), 0);
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -1);

    qr = lv_qrcode_create(scr);
    lv_qrcode_set_size(qr, BSP_LCD_H_RES);
    lv_qrcode_set_dark_color(qr, lv_color_black());
    lv_qrcode_set_light_color(qr, lv_color_white());
    lv_qrcode_set_quiet_zone(qr, true);
    lv_obj_align(qr, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_hidden(qr, true);

    con_box = lv_obj_create(scr);
    lv_obj_set_size(con_box, 128, 112);
    lv_obj_set_pos(con_box, 0, 0);
    lv_obj_set_style_pad_all(con_box, 1, 0);
    lv_obj_set_style_border_width(con_box, 0, 0);
    lv_obj_set_style_bg_color(con_box, lv_color_black(), 0);
    lv_obj_set_scrollbar_mode(con_box, LV_SCROLLBAR_MODE_OFF);
    con_label = lv_label_create(con_box);
    lv_obj_set_style_text_font(con_label, &lv_font_montserrat_10, 0);
    lv_obj_set_width(con_label, 124);
    lv_label_set_long_mode(con_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_hidden(con_box, true);

    bsp_display_unlock();
    bsp_display_backlight_on();

    xTaskCreate(ui_task, "ui", 6144, NULL, 4, NULL);
}
