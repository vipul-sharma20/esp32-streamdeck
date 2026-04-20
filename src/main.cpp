// CrowPanel 7" ESP32-S3 — Stream Deck (3x3 tile grid over WiFi/HTTP)
// Display: 800x480 RGB LCD, double-buffered LVGL full_refresh mode
// Touch:   GT911 via direct I2C (0x5D or 0x14)
// Network: WiFi STA, POSTs {"key": "<id>"} to SERVER_HOST:SERVER_PORT/tap

#include <Arduino.h>
#include <Arduino_GFX_Library.h>
#include <Wire.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <lvgl.h>
#include "secrets.h"

#ifndef ENABLE_NOTES_LAYER
#define ENABLE_NOTES_LAYER 1
#endif

#if ENABLE_NOTES_LAYER
#include <ArduinoJson.h>
#endif

// ---------- Pins ----------
#define TFT_BL 2
#define TOUCH_SDA 19
#define TOUCH_SCL 20

// ---------- Display ----------
Arduino_ESP32RGBPanel *rgbpanel = new Arduino_ESP32RGBPanel(
    41, 40, 39, 0,
    14, 21, 47, 48, 45,
    9,  46, 3,  8,  16, 1,
    15, 7,  6,  5,  4,
    0, 40, 48, 40,
    0, 1,  31, 13,
    1, 15000000);

Arduino_RGB_Display *gfx = new Arduino_RGB_Display(800, 480, rgbpanel, 0, false);

// ---------- Touch (GT911 direct I2C) ----------
static uint8_t gt911_addr = 0x5D;
static constexpr uint16_t GT911_REG_STATUS = 0x814E;
static constexpr uint16_t GT911_REG_POINT1 = 0x8150;

static bool gt911_probe(uint8_t addr) {
    Wire.beginTransmission(addr);
    return Wire.endTransmission() == 0;
}

static bool gt911_read(uint16_t reg, uint8_t *buf, size_t n) {
    Wire.beginTransmission(gt911_addr);
    Wire.write((uint8_t)(reg >> 8));
    Wire.write((uint8_t)(reg & 0xFF));
    if (Wire.endTransmission(false) != 0) return false;
    size_t got = Wire.requestFrom((int)gt911_addr, (int)n);
    if (got != n) return false;
    for (size_t i = 0; i < n; i++) buf[i] = Wire.read();
    return true;
}

static void gt911_write(uint16_t reg, uint8_t val) {
    Wire.beginTransmission(gt911_addr);
    Wire.write((uint8_t)(reg >> 8));
    Wire.write((uint8_t)(reg & 0xFF));
    Wire.write(val);
    Wire.endTransmission();
}

static bool gt911_read_point(uint16_t &x, uint16_t &y) {
    uint8_t status;
    if (!gt911_read(GT911_REG_STATUS, &status, 1)) return false;
    if ((status & 0x80) == 0) return false;
    uint8_t touches = status & 0x0F;
    bool has = false;
    if (touches > 0) {
        uint8_t p[4];
        if (gt911_read(GT911_REG_POINT1, p, 4)) {
            x = (uint16_t)p[0] | ((uint16_t)p[1] << 8);
            y = (uint16_t)p[2] | ((uint16_t)p[3] << 8);
            has = true;
        }
    }
    gt911_write(GT911_REG_STATUS, 0);
    return has;
}

// ---------- LVGL ----------
static const uint32_t SCREEN_W = 800;
static const uint32_t SCREEN_H = 480;
static lv_disp_draw_buf_t draw_buf;
static lv_color_t *lvgl_buf;
static lv_color_t *live_fb;
static SemaphoreHandle_t lvgl_mux;
static volatile bool fb_dirty = false;

static void lvgl_flush_cb(lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *color_p) {
    if (lv_disp_flush_is_last(drv)) {
        memcpy(live_fb, lvgl_buf, SCREEN_W * SCREEN_H * sizeof(lv_color_t));
        fb_dirty = true;
    }
    lv_disp_flush_ready(drv);
}

static void lvgl_touch_cb(lv_indev_drv_t *drv, lv_indev_data_t *data) {
    static uint16_t last_x = 0, last_y = 0;
    static bool pressed = false;
    uint16_t x, y;
    if (gt911_read_point(x, y)) {
        last_x = x; last_y = y; pressed = true;
    } else {
        pressed = false;
    }
    data->point.x = last_x;
    data->point.y = last_y;
    data->state = pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

static void lvgl_task(void *arg) {
    while (true) {
        if (xSemaphoreTake(lvgl_mux, portMAX_DELAY) == pdTRUE) {
            lv_timer_handler();
            if (fb_dirty) {
                fb_dirty = false;
                gfx->flush();
            }
            xSemaphoreGive(lvgl_mux);
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

// ---------- Actions ----------
struct Tile {
    const char *key;        // id sent to server
    const char *label;      // shown on tile
    const char *icon;       // LVGL symbol
    uint32_t    accent;     // accent color
};

static const Tile TILES[9] = {
    { "mute_mic",      "Mic Mute",   LV_SYMBOL_AUDIO,   0x3B82F6 },
    { "play_pause",    "Play/Pause", LV_SYMBOL_PLAY,    0x22C55E },
    { "next_track",    "Next",       LV_SYMBOL_NEXT,    0x22C55E },
    { "vol_down",      "Vol Down",   LV_SYMBOL_LEFT,    0x22C55E },
    { "vol_up",        "Vol Up",     LV_SYMBOL_RIGHT,   0x22C55E },
    { "dnd_toggle",    "DND",        LV_SYMBOL_BELL,    0xF97316 },
    { "open_slack",    "Slack",      LV_SYMBOL_ENVELOPE,0x3B82F6 },
    { "open_terminal", "Alacritty",  LV_SYMBOL_SETTINGS,0xF97316 },
    { "lock_screen",   "Lock",       LV_SYMBOL_CLOSE,   0xEF4444 },
};

static lv_obj_t *status_label = nullptr;

// Layers
static lv_obj_t *layer_deck = nullptr;
#if ENABLE_NOTES_LAYER
static lv_obj_t *layer_notes = nullptr;
static lv_obj_t *notes_label = nullptr;
static lv_obj_t *notes_scroll = nullptr;
static lv_obj_t *tab_deck_btn = nullptr;
static lv_obj_t *tab_notes_btn = nullptr;

static volatile bool notes_layer_active = false;
static volatile double last_diary_mtime = 0;
static char notes_text_buf[8192];
#endif

static void set_status(const char *msg, uint32_t color = 0x8FA3B8) {
    if (!status_label) return;
    lv_label_set_text(status_label, msg);
    lv_obj_set_style_text_color(status_label, lv_color_hex(color), 0);
}

// POST {"key":"<id>"} to server. Fire-and-forget with short timeout so UI never blocks long.
static void post_tap(const char *key) {
    if (WiFi.status() != WL_CONNECTED) {
        set_status("WiFi offline", 0xEF4444);
        return;
    }
    HTTPClient http;
    char url[96];
    snprintf(url, sizeof(url), "http://%s:%u/tap", SERVER_HOST, SERVER_PORT);
    http.setConnectTimeout(1500);
    http.setTimeout(2500);
    http.begin(url);
    http.addHeader("Content-Type", "application/json");
    char body[96];
    snprintf(body, sizeof(body), "{\"key\":\"%s\"}", key);
    int code = http.POST((uint8_t *)body, strlen(body));
    http.end();
    if (code > 0 && code < 300) {
        char msg[64];
        snprintf(msg, sizeof(msg), "OK: %s", key);
        set_status(msg, 0x22C55E);
    } else {
        char msg[64];
        snprintf(msg, sizeof(msg), "HTTP %d: %s", code, key);
        set_status(msg, 0xEF4444);
    }
}

// Tap callback: runs on LVGL task thread; we dispatch HTTP directly (short timeout).
static void tile_clicked_cb(lv_event_t *e) {
    Tile *t = (Tile *)lv_event_get_user_data(e);
    Serial.printf("tap: %s\n", t->key);
    post_tap(t->key);
}

#if ENABLE_NOTES_LAYER
// ---------- Diary fetch ----------
static bool http_get_text(const char *path, char *out, size_t out_sz) {
    if (WiFi.status() != WL_CONNECTED) return false;
    HTTPClient http;
    char url[128];
    snprintf(url, sizeof(url), "http://%s:%u%s", SERVER_HOST, SERVER_PORT, path);
    http.setConnectTimeout(1500);
    http.setTimeout(3000);
    http.begin(url);
    int code = http.GET();
    if (code < 200 || code >= 300) {
        http.end();
        return false;
    }
    String body = http.getString();
    http.end();
    strncpy(out, body.c_str(), out_sz - 1);
    out[out_sz - 1] = '\0';
    return true;
}

static double parse_mtime(const char *json) {
    // tiny parser: find "mtime": and read the number
    const char *p = strstr(json, "\"mtime\":");
    if (!p) return 0;
    p += 8;
    while (*p == ' ') p++;
    return atof(p);
}

static void add_block(lv_obj_t *parent, const char *type, const char *text, bool done, int indent) {
    lv_obj_t *lab = lv_label_create(parent);
    lv_label_set_long_mode(lab, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(lab, lv_obj_get_content_width(parent));

    if (strcmp(type, "h1") == 0 || strcmp(type, "h2") == 0) {
        lv_label_set_text(lab, text);
        lv_obj_set_style_text_font(lab, &lv_font_montserrat_24, 0);
        lv_obj_set_style_text_color(lab, lv_color_hex(0xFFFFFF), 0);
        lv_obj_set_style_pad_top(lab, 10, 0);
        lv_obj_set_style_pad_bottom(lab, 4, 0);
    } else if (strcmp(type, "h3") == 0) {
        lv_label_set_text(lab, text);
        lv_obj_set_style_text_font(lab, &lv_font_montserrat_20, 0);
        lv_obj_set_style_text_color(lab, lv_color_hex(0x3B82F6), 0);
        lv_obj_set_style_pad_top(lab, 6, 0);
    } else if (strcmp(type, "todo") == 0) {
        char buf[512];
        snprintf(buf, sizeof(buf), "%s %s",
                 done ? LV_SYMBOL_OK : "[ ]",
                 text);
        lv_label_set_text(lab, buf);
        lv_obj_set_style_text_font(lab, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(lab,
            lv_color_hex(done ? 0x6B7280 : 0xE2E8F0), 0);
        if (done) {
            lv_obj_set_style_text_decor(lab, LV_TEXT_DECOR_STRIKETHROUGH, 0);
        }
        lv_obj_set_style_pad_left(lab, 8, 0);
    } else if (strcmp(type, "bullet") == 0) {
        char buf[512];
        snprintf(buf, sizeof(buf), "%s %s",
                 LV_SYMBOL_BULLET, text);
        lv_label_set_text(lab, buf);
        lv_obj_set_style_text_font(lab, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(lab, lv_color_hex(0xCBD5E1), 0);
        lv_obj_set_style_pad_left(lab, 8 + indent * 20, 0);
    } else if (strcmp(type, "spacer") == 0) {
        lv_label_set_text(lab, "");
        lv_obj_set_height(lab, 8);
    } else {
        lv_label_set_text(lab, text);
        lv_obj_set_style_text_font(lab, &lv_font_montserrat_16, 0);
        lv_obj_set_style_text_color(lab, lv_color_hex(0xE2E8F0), 0);
    }
}

static void refresh_notes_if_changed() {
    if (WiFi.status() != WL_CONNECTED) return;
    // Cheap mtime check first
    char mtime_buf[128];
    if (!http_get_text("/diary/today/mtime", mtime_buf, sizeof(mtime_buf))) return;
    double mt = parse_mtime(mtime_buf);
    if (mt == last_diary_mtime) return;

    // Fetch full AST
    if (!http_get_text("/diary/today.json", notes_text_buf, sizeof(notes_text_buf))) return;
    last_diary_mtime = mt;

    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, notes_text_buf);
    if (err) {
        Serial.printf("notes JSON parse error: %s\n", err.c_str());
        return;
    }

    xSemaphoreTake(lvgl_mux, portMAX_DELAY);
    // Wipe previous children (we keep the scroll container itself)
    lv_obj_clean(notes_scroll);
    // Set a vertical flex layout for automatic stacking
    lv_obj_set_flex_flow(notes_scroll, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(notes_scroll, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(notes_scroll, 2, 0);

    JsonArray blocks = doc["blocks"].as<JsonArray>();
    for (JsonObject b : blocks) {
        const char *type = b["type"] | "paragraph";
        const char *text = b["text"] | "";
        bool done = b["done"] | false;
        int indent = b["indent"] | 0;
        add_block(notes_scroll, type, text, done, indent);
    }
    xSemaphoreGive(lvgl_mux);
}
#endif  // ENABLE_NOTES_LAYER

#if ENABLE_NOTES_LAYER
static void switch_layer(bool notes);

static void tab_clicked_cb(lv_event_t *e) {
    bool to_notes = (bool)(intptr_t)lv_event_get_user_data(e);
    switch_layer(to_notes);
}
#endif

static void build_header_and_tabs(lv_obj_t *scr) {
    lv_obj_t *header = lv_obj_create(scr);
    lv_obj_set_size(header, SCREEN_W, 44);
    lv_obj_align(header, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_bg_color(header, lv_color_hex(0x0B1220), 0);
    lv_obj_set_style_border_width(header, 0, 0);
    lv_obj_set_style_pad_all(header, 4, 0);
    lv_obj_set_scrollbar_mode(header, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(header, LV_OBJ_FLAG_SCROLLABLE);

#if ENABLE_NOTES_LAYER
    tab_deck_btn = lv_btn_create(header);
    lv_obj_set_size(tab_deck_btn, 110, 36);
    lv_obj_align(tab_deck_btn, LV_ALIGN_LEFT_MID, 4, 0);
    lv_obj_set_style_radius(tab_deck_btn, 8, 0);
    lv_obj_set_style_border_width(tab_deck_btn, 0, 0);
    lv_obj_set_style_shadow_width(tab_deck_btn, 0, 0);
    lv_obj_add_event_cb(tab_deck_btn, tab_clicked_cb, LV_EVENT_CLICKED, (void *)0);
    lv_obj_t *td_lab = lv_label_create(tab_deck_btn);
    lv_label_set_text(td_lab, "Deck");
    lv_obj_set_style_text_font(td_lab, &lv_font_montserrat_16, 0);
    lv_obj_center(td_lab);

    tab_notes_btn = lv_btn_create(header);
    lv_obj_set_size(tab_notes_btn, 110, 36);
    lv_obj_align(tab_notes_btn, LV_ALIGN_LEFT_MID, 120, 0);
    lv_obj_set_style_radius(tab_notes_btn, 8, 0);
    lv_obj_set_style_border_width(tab_notes_btn, 0, 0);
    lv_obj_set_style_shadow_width(tab_notes_btn, 0, 0);
    lv_obj_add_event_cb(tab_notes_btn, tab_clicked_cb, LV_EVENT_CLICKED, (void *)1);
    lv_obj_t *tn_lab = lv_label_create(tab_notes_btn);
    lv_label_set_text(tn_lab, "Notes");
    lv_obj_set_style_text_font(tn_lab, &lv_font_montserrat_16, 0);
    lv_obj_center(tn_lab);
#else
    lv_obj_t *title = lv_label_create(header);
    lv_label_set_text(title, "Stream Deck");
    lv_obj_set_style_text_color(title, lv_color_hex(0xE2E8F0), 0);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_24, 0);
    lv_obj_align(title, LV_ALIGN_LEFT_MID, 8, 0);
#endif

    status_label = lv_label_create(header);
    lv_label_set_text(status_label, "booting...");
    lv_obj_set_style_text_color(status_label, lv_color_hex(0x8FA3B8), 0);
    lv_obj_set_style_text_font(status_label, &lv_font_montserrat_14, 0);
    lv_obj_align(status_label, LV_ALIGN_RIGHT_MID, -8, 0);
}

static void build_deck_layer(lv_obj_t *parent) {
    layer_deck = lv_obj_create(parent);
    lv_obj_set_size(layer_deck, SCREEN_W, SCREEN_H - 44);
    lv_obj_align(layer_deck, LV_ALIGN_TOP_MID, 0, 44);
    lv_obj_set_style_bg_color(layer_deck, lv_color_hex(0x0B1220), 0);
    lv_obj_set_style_border_width(layer_deck, 0, 0);
    lv_obj_set_style_pad_all(layer_deck, 0, 0);
    lv_obj_set_scrollbar_mode(layer_deck, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(layer_deck, LV_OBJ_FLAG_SCROLLABLE);

    const int GAP = 12;
    const int MARGIN_X = 12;
    const int INNER_TOP = 8;
    const int INNER_BOT = 8;
    const int inner_h = (SCREEN_H - 44);
    const int TILE_W = (SCREEN_W - 2 * MARGIN_X - 2 * GAP) / 3;
    const int TILE_H = (inner_h - INNER_TOP - INNER_BOT - 2 * GAP) / 3;

    for (int i = 0; i < 9; i++) {
        int col = i % 3;
        int row = i / 3;
        const Tile *t = &TILES[i];

        lv_obj_t *tile = lv_btn_create(layer_deck);
        lv_obj_set_size(tile, TILE_W, TILE_H);
        lv_obj_set_pos(tile,
                       MARGIN_X + col * (TILE_W + GAP),
                       INNER_TOP + row * (TILE_H + GAP));

        lv_obj_set_style_bg_color(tile, lv_color_hex(0x1E293B), LV_PART_MAIN | LV_STATE_DEFAULT);
        lv_obj_set_style_bg_color(tile, lv_color_hex(0x334155), LV_PART_MAIN | LV_STATE_PRESSED);
        lv_obj_set_style_radius(tile, 16, 0);
        lv_obj_set_style_border_width(tile, 0, 0);
        lv_obj_set_style_shadow_width(tile, 0, 0);
        lv_obj_set_style_pad_all(tile, 0, 0);

        lv_obj_t *accent = lv_obj_create(tile);
        lv_obj_set_size(accent, 6, LV_PCT(100));
        lv_obj_align(accent, LV_ALIGN_LEFT_MID, 0, 0);
        lv_obj_set_style_bg_color(accent, lv_color_hex(t->accent), 0);
        lv_obj_set_style_border_width(accent, 0, 0);
        lv_obj_set_style_radius(accent, 3, 0);
        lv_obj_set_scrollbar_mode(accent, LV_SCROLLBAR_MODE_OFF);
        lv_obj_clear_flag(accent, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *icon = lv_label_create(tile);
        lv_label_set_text(icon, t->icon);
        lv_obj_set_style_text_color(icon, lv_color_hex(t->accent), 0);
        lv_obj_set_style_text_font(icon, &lv_font_montserrat_32, 0);
        lv_obj_align(icon, LV_ALIGN_CENTER, 0, -14);

        lv_obj_t *lab = lv_label_create(tile);
        lv_label_set_text(lab, t->label);
        lv_obj_set_style_text_color(lab, lv_color_hex(0xE2E8F0), 0);
        lv_obj_set_style_text_font(lab, &lv_font_montserrat_16, 0);
        lv_obj_align(lab, LV_ALIGN_CENTER, 0, 22);

        lv_obj_add_event_cb(tile, tile_clicked_cb, LV_EVENT_CLICKED, (void *)t);
    }
}

#if ENABLE_NOTES_LAYER
static void build_notes_layer(lv_obj_t *parent) {
    layer_notes = lv_obj_create(parent);
    lv_obj_set_size(layer_notes, SCREEN_W, SCREEN_H - 44);
    lv_obj_align(layer_notes, LV_ALIGN_TOP_MID, 0, 44);
    lv_obj_set_style_bg_color(layer_notes, lv_color_hex(0x0B1220), 0);
    lv_obj_set_style_border_width(layer_notes, 0, 0);
    lv_obj_set_style_pad_all(layer_notes, 12, 0);
    lv_obj_set_scrollbar_mode(layer_notes, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(layer_notes, LV_OBJ_FLAG_SCROLLABLE);

    // Scrollable container
    notes_scroll = lv_obj_create(layer_notes);
    lv_obj_set_size(notes_scroll, SCREEN_W - 24, SCREEN_H - 44 - 24);
    lv_obj_align(notes_scroll, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_bg_color(notes_scroll, lv_color_hex(0x111827), 0);
    lv_obj_set_style_radius(notes_scroll, 12, 0);
    lv_obj_set_style_border_width(notes_scroll, 0, 0);
    lv_obj_set_style_pad_all(notes_scroll, 16, 0);
    lv_obj_set_scroll_dir(notes_scroll, LV_DIR_VER);

    // Initial placeholder; will be replaced by refresh_notes_if_changed()
    notes_label = lv_label_create(notes_scroll);
    lv_label_set_text(notes_label, "Loading today's diary...");
    lv_obj_set_style_text_color(notes_label, lv_color_hex(0x8FA3B8), 0);
    lv_obj_set_style_text_font(notes_label, &lv_font_montserrat_16, 0);
}

static void switch_layer(bool to_notes) {
    notes_layer_active = to_notes;
    if (to_notes) {
        lv_obj_add_flag(layer_deck, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(layer_notes, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_bg_color(tab_deck_btn, lv_color_hex(0x1E293B), 0);
        lv_obj_set_style_bg_color(tab_notes_btn, lv_color_hex(0x3B82F6), 0);
        last_diary_mtime = 0;  // force immediate fetch in loop()
    } else {
        lv_obj_clear_flag(layer_deck, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(layer_notes, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_bg_color(tab_deck_btn, lv_color_hex(0x3B82F6), 0);
        lv_obj_set_style_bg_color(tab_notes_btn, lv_color_hex(0x1E293B), 0);
    }
}
#endif  // ENABLE_NOTES_LAYER

static void build_ui() {
    lv_obj_t *scr = lv_scr_act();
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x0B1220), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_set_scrollbar_mode(scr, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    build_header_and_tabs(scr);
    build_deck_layer(scr);
#if ENABLE_NOTES_LAYER
    build_notes_layer(scr);
    switch_layer(false);
#endif
}

// ---------- WiFi ----------
static void wifi_connect() {
    Serial.printf("WiFi: connecting to %s...\n", WIFI_SSID);
    WiFi.mode(WIFI_STA);
    WiFi.begin(WIFI_SSID, WIFI_PASS);
    uint32_t start = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - start < 15000) {
        delay(200);
    }
    if (WiFi.status() == WL_CONNECTED) {
        Serial.printf("WiFi ok: %s  IP=%s  RSSI=%d\n",
                      WIFI_SSID, WiFi.localIP().toString().c_str(), WiFi.RSSI());
        char buf[48];
        snprintf(buf, sizeof(buf), "WiFi: %s", WiFi.localIP().toString().c_str());
        set_status(buf, 0x22C55E);
    } else {
        Serial.println("WiFi FAILED");
        set_status("WiFi failed", 0xEF4444);
    }
}

// ---------- Setup ----------
void setup() {
    Serial.begin(115200);
    delay(500);
    Serial.println("\n=== CrowPanel Stream Deck boot ===");

    pinMode(TFT_BL, OUTPUT);
    digitalWrite(TFT_BL, HIGH);

    if (!gfx->begin()) {
        Serial.println("gfx->begin() FAILED");
        while (true) delay(1000);
    }
    gfx->fillScreen(BLACK);

    Wire.begin(TOUCH_SDA, TOUCH_SCL);
    Wire.setClock(100000);
    if (gt911_probe(0x5D)) gt911_addr = 0x5D;
    else if (gt911_probe(0x14)) gt911_addr = 0x14;
    Serial.printf("GT911 @ 0x%02X\n", gt911_addr);

    lv_init();
    live_fb = (lv_color_t *)gfx->getFramebuffer();
    lvgl_buf = (lv_color_t *)heap_caps_malloc(SCREEN_W * SCREEN_H * sizeof(lv_color_t),
                                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    assert(live_fb && lvgl_buf);
    memcpy(lvgl_buf, live_fb, SCREEN_W * SCREEN_H * sizeof(lv_color_t));
    lv_disp_draw_buf_init(&draw_buf, lvgl_buf, nullptr, SCREEN_W * SCREEN_H);

    static lv_disp_drv_t disp_drv;
    lv_disp_drv_init(&disp_drv);
    disp_drv.hor_res = SCREEN_W;
    disp_drv.ver_res = SCREEN_H;
    disp_drv.flush_cb = lvgl_flush_cb;
    disp_drv.draw_buf = &draw_buf;
    disp_drv.direct_mode = 1;
    disp_drv.full_refresh = 1;
    lv_disp_drv_register(&disp_drv);

    static lv_indev_drv_t indev_drv;
    lv_indev_drv_init(&indev_drv);
    indev_drv.type = LV_INDEV_TYPE_POINTER;
    indev_drv.read_cb = lvgl_touch_cb;
    lv_indev_drv_register(&indev_drv);

    lvgl_mux = xSemaphoreCreateMutex();
    xTaskCreatePinnedToCore(lvgl_task, "lvgl", 8 * 1024, nullptr, 2, nullptr, 1);

    xSemaphoreTake(lvgl_mux, portMAX_DELAY);
    build_ui();
    xSemaphoreGive(lvgl_mux);

    wifi_connect();
    Serial.println("setup done");
}

void loop() {
    static uint32_t last_wifi_check = 0;
    static uint32_t last_notes_poll = 0;
    uint32_t now = millis();

    if (now - last_wifi_check > 5000) {
        last_wifi_check = now;
        if (WiFi.status() != WL_CONNECTED) {
            Serial.println("WiFi dropped, reconnecting...");
            WiFi.reconnect();
        }
    }

#if ENABLE_NOTES_LAYER
    if (notes_layer_active && now - last_notes_poll > 3000) {
        last_notes_poll = now;
        refresh_notes_if_changed();
    }
#endif

    vTaskDelay(pdMS_TO_TICKS(200));
}
