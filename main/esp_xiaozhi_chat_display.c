/*
 * 自定义桌面 UI：
 *   顶部状态栏 | 左侧摄像头取景器 | 右侧设备状态/触摸按钮 | 底部语音提示
 *
 * 取景器中的 320x240 摄像头图像作为一个 lv_image 在 LVGL 里正常参与渲染，
 * 只在左侧取景框内刷新，不再全屏直刷 LCD。这样能保证和顶部/右侧/底部 UI
 * 共存，也避免 SPI LCD 直接从 PSRAM DMA 取图像造成的花屏。
 */

#include "esp_xiaozhi_chat_display.h"

#include "esp_board_manager_adapter.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "lvgl.h"
#include "lcd/lcd.h"
#include "camera_preview.h"
#include "esp_xiaozhi_chat_app.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

LV_FONT_DECLARE(font_puhui_14_1);
LV_FONT_DECLARE(font_puhui_16_4);
LV_FONT_DECLARE(font_puhui_20_4);

extern esp_lcd_panel_io_handle_t io_handle;
extern esp_lcd_panel_handle_t panel_handle;

#define UI_WIDTH 480
#define UI_HEIGHT 320

// 触摸坐标调试日志：正常运行时关闭；需要重新标定触摸时改为 1 重新编译。
#ifndef CAMERA_UI_TOUCH_DEBUG_LOG
#define CAMERA_UI_TOUCH_DEBUG_LOG 0
#endif
#define TOP_BAR_H 36
#define CAMERA_X 0
#define CAMERA_Y TOP_BAR_H
#define CAMERA_W 320
#define CAMERA_H 240
#define PANEL_X CAMERA_W
#define PANEL_Y TOP_BAR_H
#define PANEL_W 160
#define PANEL_H 240
#define BOTTOM_Y (TOP_BAR_H + CAMERA_H)
#define BOTTOM_H (UI_HEIGHT - BOTTOM_Y)
#define ROW_H 32
#define ROW_GAP 4
#define UI_BLACK_FILL_ROWS 10

#define CAMERA_MIRROR_X 1
#define CAMERA_MESSAGE_BG 0x050A12

static const char *TAG = "CAMERA_UI";

typedef struct {
    lv_color_t bg;
    lv_color_t bar;
    lv_color_t panel;
    lv_color_t card;
    lv_color_t card_alt;
    lv_color_t text;
    lv_color_t muted;
    lv_color_t accent;
    lv_color_t accent_text;
    lv_color_t border;
    lv_color_t online;
    lv_color_t led_on;
} ui_theme_t;

static ui_theme_t s_theme;
static bool s_theme_dark = true;
static bool s_online = false;
static bool s_led_on = false;
static bool s_display_inited;
static bool s_lvgl_inited;
static bool s_lvgl_port_inited;

static lv_display_t *s_lv_disp;
static lv_obj_t *s_screen;
static lv_obj_t *s_topbar;
static lv_obj_t *s_title;
static lv_obj_t *s_status;
static lv_obj_t *s_wifi;
static lv_obj_t *s_wifi_setup_btn;
static lv_obj_t *s_wifi_setup_label;
static lv_obj_t *s_camera_box;
static lv_obj_t *s_camera_image;
static lv_obj_t *s_camera_placeholder;
static lv_obj_t *s_camera_click;
static lv_obj_t *s_camera_msg;
static lv_obj_t *s_camera_msg_title;
static lv_obj_t *s_camera_msg_text;
static lv_obj_t *s_camera_msg_hint;
static lv_obj_t *s_panel;
static lv_obj_t *s_led_row;
static lv_obj_t *s_led_label;
static lv_obj_t *s_led_value;
static lv_obj_t *s_vol_row;
static lv_obj_t *s_vol_label;
static lv_obj_t *s_vol_value;
static lv_obj_t *s_vol_minus;
static lv_obj_t *s_vol_plus;
static lv_obj_t *s_vol_minus_label;
static lv_obj_t *s_vol_plus_label;
static lv_obj_t *s_bri_row;
static lv_obj_t *s_bri_label;
static lv_obj_t *s_bri_value;
static lv_obj_t *s_bri_minus;
static lv_obj_t *s_bri_plus;
static lv_obj_t *s_bri_minus_label;
static lv_obj_t *s_bri_plus_label;
static lv_obj_t *s_theme_row;
static lv_obj_t *s_theme_label;
static lv_obj_t *s_theme_value;
static lv_obj_t *s_photo_btn;
static lv_obj_t *s_photo_label;
static lv_obj_t *s_photo_hint;
static lv_obj_t *s_bottom;
static lv_obj_t *s_bottom_hint;

static uint8_t *s_camera_buf;
static lv_image_dsc_t s_camera_dsc;
static bool s_camera_msg_visible;

static bool ui_lock(void)
{
    return s_lvgl_port_inited && lvgl_port_lock(0);
}

static void ui_unlock(void)
{
    if (s_lvgl_port_inited) {
        lvgl_port_unlock();
    }
}

static void set_hidden(lv_obj_t *obj, bool hidden)
{
#if LVGL_VERSION_MAJOR > 9 || (LVGL_VERSION_MAJOR == 9 && LVGL_VERSION_MINOR >= 6)
    lv_obj_set_hidden(obj, hidden);
#else
    if (hidden) {
        lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_remove_flag(obj, LV_OBJ_FLAG_HIDDEN);
    }
#endif
}

static void strip_obj(lv_obj_t *obj)
{
    lv_obj_remove_style_all(obj);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_pad_all(obj, 0, 0);
}

static lv_obj_t *make_box(lv_obj_t *parent, int x, int y, int w, int h, lv_color_t color, int radius)
{
    lv_obj_t *obj = lv_obj_create(parent);
    if (obj == NULL) {
        return NULL;
    }
    strip_obj(obj);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_size(obj, w, h);
    lv_obj_set_style_bg_color(obj, color, 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(obj, radius, 0);
    return obj;
}

static lv_obj_t *make_label(lv_obj_t *parent, const char *text, const lv_font_t *font, lv_color_t color)
{
    lv_obj_t *label = lv_label_create(parent);
    if (label == NULL) {
        return NULL;
    }
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, color, 0);
    lv_label_set_text(label, text != NULL ? text : "");
    return label;
}

static void load_theme(bool dark)
{
    s_theme_dark = dark;
    if (dark) {
        s_theme.bg = lv_color_hex(0x0B1220);
        s_theme.bar = lv_color_hex(0x111827);
        s_theme.panel = lv_color_hex(0x0F172A);
        s_theme.card = lv_color_hex(0x1E293B);
        s_theme.card_alt = lv_color_hex(0x273548);
        s_theme.text = lv_color_hex(0xE6EDF3);
        s_theme.muted = lv_color_hex(0x94A3B8);
        s_theme.accent = lv_color_hex(0x58A6FF);
        s_theme.accent_text = lv_color_hex(0x06121F);
        s_theme.border = lv_color_hex(0x334155);
        s_theme.online = lv_color_hex(0x22C55E);
        s_theme.led_on = lv_color_hex(0xFACC15);
    } else {
        s_theme.bg = lv_color_hex(0xF4F7FB);
        s_theme.bar = lv_color_hex(0xE2E8F0);
        s_theme.panel = lv_color_hex(0xF8FAFC);
        s_theme.card = lv_color_hex(0xFFFFFF);
        s_theme.card_alt = lv_color_hex(0xDCE6F3);
        s_theme.text = lv_color_hex(0x0F172A);
        s_theme.muted = lv_color_hex(0x64748B);
        s_theme.accent = lv_color_hex(0x0969DA);
        s_theme.accent_text = lv_color_hex(0xFFFFFF);
        s_theme.border = lv_color_hex(0xCBD5E1);
        s_theme.online = lv_color_hex(0x16A34A);
        s_theme.led_on = lv_color_hex(0xCA8A04);
    }
}

static void refresh_wifi_label_locked(void)
{
    if (s_wifi == NULL) {
        return;
    }
    lv_label_set_text(s_wifi, s_online ? "Wi-Fi ● 在线" : "Wi-Fi ○ 离线");
    lv_obj_set_style_text_color(s_wifi, s_online ? s_theme.online : s_theme.muted, 0);
}

static void apply_theme_locked(void)
{
    if (s_screen == NULL) {
        return;
    }

    lv_obj_set_style_bg_color(s_screen, s_theme.bg, 0);
    lv_obj_set_style_bg_color(s_topbar, s_theme.bar, 0);
    lv_obj_set_style_bg_color(s_panel, s_theme.panel, 0);
    lv_obj_set_style_bg_color(s_bottom, s_theme.bar, 0);

    lv_obj_set_style_text_color(s_title, s_theme.text, 0);
    lv_obj_set_style_text_color(s_status, s_theme.accent, 0);
    lv_obj_set_style_text_color(s_bottom_hint, s_theme.muted, 0);
    lv_obj_set_style_text_color(s_camera_placeholder, s_theme.muted, 0);
    lv_obj_set_style_text_color(s_photo_hint, s_theme.muted, 0);

    lv_obj_set_style_bg_color(s_led_row, s_theme.card, 0);
    lv_obj_set_style_bg_color(s_vol_row, s_theme.card, 0);
    lv_obj_set_style_bg_color(s_bri_row, s_theme.card, 0);
    lv_obj_set_style_bg_color(s_theme_row, s_theme.card, 0);
    lv_obj_set_style_border_color(s_led_row, s_theme.border, 0);
    lv_obj_set_style_border_color(s_vol_row, s_theme.border, 0);
    lv_obj_set_style_border_color(s_bri_row, s_theme.border, 0);
    lv_obj_set_style_border_color(s_theme_row, s_theme.border, 0);

    lv_obj_set_style_text_color(s_led_label, s_theme.text, 0);
    lv_obj_set_style_text_color(s_vol_label, s_theme.text, 0);
    lv_obj_set_style_text_color(s_bri_label, s_theme.text, 0);
    lv_obj_set_style_text_color(s_theme_label, s_theme.text, 0);
    lv_obj_set_style_text_color(s_vol_value, s_theme.text, 0);
    lv_obj_set_style_text_color(s_bri_value, s_theme.text, 0);
    lv_obj_set_style_text_color(s_theme_value, s_theme.text, 0);
    lv_obj_set_style_text_color(s_led_value, s_led_on ? s_theme.led_on : s_theme.muted, 0);

    lv_obj_set_style_bg_color(s_vol_minus, s_theme.card_alt, 0);
    lv_obj_set_style_bg_color(s_vol_plus, s_theme.card_alt, 0);
    lv_obj_set_style_bg_color(s_bri_minus, s_theme.card_alt, 0);
    lv_obj_set_style_bg_color(s_bri_plus, s_theme.card_alt, 0);
    lv_obj_set_style_text_color(s_vol_minus_label, s_theme.text, 0);
    lv_obj_set_style_text_color(s_vol_plus_label, s_theme.text, 0);
    lv_obj_set_style_text_color(s_bri_minus_label, s_theme.text, 0);
    lv_obj_set_style_text_color(s_bri_plus_label, s_theme.text, 0);

    lv_obj_set_style_bg_color(s_photo_btn, s_theme.accent, 0);
    lv_obj_set_style_text_color(s_photo_label, s_theme.accent_text, 0);
    lv_obj_set_style_bg_color(s_wifi_setup_btn, s_theme.accent, 0);
    lv_obj_set_style_text_color(s_wifi_setup_label, s_theme.accent_text, 0);

    lv_label_set_text(s_theme_value, s_theme_dark ? "深色" : "浅色");
    refresh_wifi_label_locked();
}

#if CAMERA_UI_TOUCH_DEBUG_LOG
static void log_tap_point(const char *label)
{
    lv_point_t point = {0};
    lv_indev_t *indev = lv_indev_active();
    if (indev != NULL) {
        lv_indev_get_point(indev, &point);
    }
    ESP_LOGI(TAG, "%s at (%d,%d)", label, (int)point.x, (int)point.y);
}
#else
static inline void log_tap_point(const char *label)
{
    (void)label;
}
#endif

static void camera_click_cb(lv_event_t *event)
{
    (void)event;
    log_tap_point("camera view tapped");
    camera_preview_camera_tapped();
}

static void led_click_cb(lv_event_t *event)
{
    (void)event;
    log_tap_point("LED button tapped");
    esp_xiaozhi_chat_app_toggle_led();
}

static void theme_click_cb(lv_event_t *event)
{
    (void)event;
    log_tap_point("theme button tapped");
    esp_xiaozhi_chat_app_toggle_theme();
}

static void photo_click_cb(lv_event_t *event)
{
    (void)event;
    log_tap_point("photo button tapped");
    camera_preview_photo_requested();
}

static void wifi_setup_click_cb(lv_event_t *event)
{
    (void)event;
    ESP_LOGI(TAG, "Wi-Fi provisioning button tapped");
    (void)esp_xiaozhi_chat_app_start_wifi_provisioning();
}

static void volume_step_cb(lv_event_t *event)
{
    intptr_t delta = (intptr_t)lv_event_get_user_data(event);
    ESP_LOGI(TAG, "volume %s tapped", delta > 0 ? "+" : "-");
    esp_xiaozhi_chat_app_adjust_volume((int)delta);
}

static void brightness_step_cb(lv_event_t *event)
{
    intptr_t delta = (intptr_t)lv_event_get_user_data(event);
    ESP_LOGI(TAG, "brightness %s tapped", delta > 0 ? "+" : "-");
    esp_xiaozhi_chat_app_adjust_brightness((int)delta);
}

static void fill_panel_black(void)
{
    size_t row_bytes = UI_WIDTH * sizeof(uint16_t);
    size_t chunk_bytes = row_bytes * UI_BLACK_FILL_ROWS;
    uint16_t *chunk = heap_caps_malloc(chunk_bytes, MALLOC_CAP_8BIT | MALLOC_CAP_DMA);
    if (chunk == NULL) {
        chunk = heap_caps_malloc(row_bytes, MALLOC_CAP_8BIT | MALLOC_CAP_DMA);
        if (chunk == NULL) {
            return;
        }
        memset(chunk, 0, row_bytes);
        for (int y = 0; y < UI_HEIGHT; ++y) {
            esp_lcd_panel_draw_bitmap(panel_handle, 0, y, UI_WIDTH, y + 1, chunk);
        }
        heap_caps_free(chunk);
        return;
    }

    memset(chunk, 0, chunk_bytes);
    for (int y = 0; y < UI_HEIGHT; y += UI_BLACK_FILL_ROWS) {
        int rows = UI_HEIGHT - y;
        if (rows > UI_BLACK_FILL_ROWS) {
            rows = UI_BLACK_FILL_ROWS;
        }
        esp_lcd_panel_draw_bitmap(panel_handle, 0, y, UI_WIDTH, y + rows, chunk);
    }
    heap_caps_free(chunk);
}

static void create_ui_locked(void)
{
    s_screen = lv_obj_create(NULL);
    if (s_screen == NULL) {
        return;
    }
    strip_obj(s_screen);
    lv_obj_set_style_bg_opa(s_screen, LV_OPA_COVER, 0);

    s_topbar = make_box(s_screen, 0, 0, UI_WIDTH, TOP_BAR_H, s_theme.bar, 0);
    s_title = make_label(s_topbar, "ESP32-S3 AI 桌面终端", &font_puhui_16_4, s_theme.text);
    lv_obj_align(s_title, LV_ALIGN_LEFT_MID, 10, 0);

    s_status = make_label(s_topbar, "[启动中]", &font_puhui_16_4, s_theme.accent);
    lv_obj_align(s_status, LV_ALIGN_CENTER, 0, 0);

    s_wifi = make_label(s_topbar, "Wi-Fi ○ 离线", &font_puhui_14_1, s_theme.muted);
    lv_obj_align(s_wifi, LV_ALIGN_RIGHT_MID, -10, 0);

    s_wifi_setup_btn = make_box(s_topbar, 0, 0, 48, 22, s_theme.accent, 4);
    lv_obj_align(s_wifi_setup_btn, LV_ALIGN_RIGHT_MID, -108, 0);
    lv_obj_set_clickable(s_wifi_setup_btn, true);
    lv_obj_add_event_cb(s_wifi_setup_btn, wifi_setup_click_cb, LV_EVENT_CLICKED, NULL);
    s_wifi_setup_label = make_label(s_wifi_setup_btn, "配网", &font_puhui_14_1, s_theme.accent_text);
    lv_obj_align(s_wifi_setup_label, LV_ALIGN_CENTER, 0, 0);

    s_camera_box = make_box(s_screen, CAMERA_X, CAMERA_Y, CAMERA_W, CAMERA_H, lv_color_hex(0x000000), 0);

    s_camera_image = lv_image_create(s_camera_box);
    lv_obj_set_pos(s_camera_image, 0, 0);
    lv_obj_set_size(s_camera_image, CAMERA_W, CAMERA_H);
    if (s_camera_buf != NULL) {
        lv_image_set_src(s_camera_image, &s_camera_dsc);
    }

    s_camera_placeholder = make_label(s_camera_box, "摄像头启动中...", &font_puhui_16_4, s_theme.muted);
    lv_obj_align(s_camera_placeholder, LV_ALIGN_CENTER, 0, 0);

    s_camera_msg = make_box(s_camera_box, 0, 0, CAMERA_W, CAMERA_H, lv_color_hex(CAMERA_MESSAGE_BG), 0);
    set_hidden(s_camera_msg, true);
    s_camera_msg_title = make_label(s_camera_msg, "正在识别", &font_puhui_20_4, lv_color_hex(0xFFFFFF));
    lv_obj_align(s_camera_msg_title, LV_ALIGN_TOP_MID, 0, 14);
    s_camera_msg_text = make_label(s_camera_msg, "请稍候...", &font_puhui_14_1, lv_color_hex(0xD8DEE7));
    lv_obj_set_style_text_align(s_camera_msg_text, LV_TEXT_ALIGN_CENTER, 0);
    // 视觉描述可能较长；超出 TEXT 区域时用省略号结束，避免从中间硬裁剪。
    // LVGL 要求在 WRAP/DOT 模式下先设置 long_mode，再设置宽高。
    lv_label_set_long_mode(s_camera_msg_text, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_camera_msg_text, 290);
    lv_obj_set_height(s_camera_msg_text, 150);
    lv_obj_align(s_camera_msg_text, LV_ALIGN_TOP_MID, 0, 54);
    s_camera_msg_hint = make_label(s_camera_msg, "", &font_puhui_14_1, lv_color_hex(0x58A6FF));
    lv_obj_align(s_camera_msg_hint, LV_ALIGN_BOTTOM_MID, 0, -10);

    s_camera_click = make_box(s_camera_box, 0, 0, CAMERA_W, CAMERA_H, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_camera_click, LV_OPA_TRANSP, 0);
    lv_obj_set_clickable(s_camera_click, true);
    lv_obj_add_event_cb(s_camera_click, camera_click_cb, LV_EVENT_CLICKED, NULL);

    s_panel = make_box(s_screen, PANEL_X, PANEL_Y, PANEL_W, PANEL_H, s_theme.panel, 0);

    int row_x = 8;
    int row_w = PANEL_W - 16;
    int led_y = 6;
    int vol_y = led_y + ROW_H + ROW_GAP;
    int bri_y = vol_y + ROW_H + ROW_GAP;
    int theme_y = bri_y + ROW_H + ROW_GAP;

    s_led_row = make_box(s_panel, row_x, led_y, row_w, ROW_H, s_theme.card, 6);
    lv_obj_set_style_border_width(s_led_row, 1, 0);
    lv_obj_set_clickable(s_led_row, true);
    lv_obj_add_event_cb(s_led_row, led_click_cb, LV_EVENT_CLICKED, NULL);
    s_led_label = make_label(s_led_row, "LED", &font_puhui_16_4, s_theme.text);
    lv_obj_align(s_led_label, LV_ALIGN_LEFT_MID, 8, 0);
    s_led_value = make_label(s_led_row, "关", &font_puhui_16_4, s_theme.muted);
    lv_obj_align(s_led_value, LV_ALIGN_RIGHT_MID, -8, 0);

    s_vol_row = make_box(s_panel, row_x, vol_y, row_w, ROW_H, s_theme.card, 6);
    lv_obj_set_style_border_width(s_vol_row, 1, 0);
    s_vol_label = make_label(s_vol_row, "音量", &font_puhui_16_4, s_theme.text);
    lv_obj_align(s_vol_label, LV_ALIGN_LEFT_MID, 8, 0);
    s_vol_value = make_label(s_vol_row, "50", &font_puhui_16_4, s_theme.text);
    lv_obj_set_width(s_vol_value, 30);
    lv_obj_set_style_text_align(s_vol_value, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_vol_value, LV_ALIGN_LEFT_MID, 48, 0);
    s_vol_minus = make_box(s_vol_row, 0, 0, 24, 22, s_theme.card_alt, 4);
    lv_obj_align(s_vol_minus, LV_ALIGN_RIGHT_MID, -34, 0);
    lv_obj_set_clickable(s_vol_minus, true);
    lv_obj_add_event_cb(s_vol_minus, volume_step_cb, LV_EVENT_CLICKED, (void *)(intptr_t)-10);
    s_vol_minus_label = make_label(s_vol_minus, "-", &font_puhui_16_4, s_theme.text);
    lv_obj_align(s_vol_minus_label, LV_ALIGN_CENTER, 0, 0);
    s_vol_plus = make_box(s_vol_row, 0, 0, 24, 22, s_theme.card_alt, 4);
    lv_obj_align(s_vol_plus, LV_ALIGN_RIGHT_MID, -6, 0);
    lv_obj_set_clickable(s_vol_plus, true);
    lv_obj_add_event_cb(s_vol_plus, volume_step_cb, LV_EVENT_CLICKED, (void *)(intptr_t)10);
    s_vol_plus_label = make_label(s_vol_plus, "+", &font_puhui_16_4, s_theme.text);
    lv_obj_align(s_vol_plus_label, LV_ALIGN_CENTER, 0, 0);

    s_bri_row = make_box(s_panel, row_x, bri_y, row_w, ROW_H, s_theme.card, 6);
    lv_obj_set_style_border_width(s_bri_row, 1, 0);
    s_bri_label = make_label(s_bri_row, "亮度", &font_puhui_16_4, s_theme.text);
    lv_obj_align(s_bri_label, LV_ALIGN_LEFT_MID, 8, 0);
    s_bri_value = make_label(s_bri_row, "80", &font_puhui_16_4, s_theme.text);
    lv_obj_set_width(s_bri_value, 30);
    lv_obj_set_style_text_align(s_bri_value, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_bri_value, LV_ALIGN_LEFT_MID, 48, 0);
    s_bri_minus = make_box(s_bri_row, 0, 0, 24, 22, s_theme.card_alt, 4);
    lv_obj_align(s_bri_minus, LV_ALIGN_RIGHT_MID, -34, 0);
    lv_obj_set_clickable(s_bri_minus, true);
    lv_obj_add_event_cb(s_bri_minus, brightness_step_cb, LV_EVENT_CLICKED, (void *)(intptr_t)-10);
    s_bri_minus_label = make_label(s_bri_minus, "-", &font_puhui_16_4, s_theme.text);
    lv_obj_align(s_bri_minus_label, LV_ALIGN_CENTER, 0, 0);
    s_bri_plus = make_box(s_bri_row, 0, 0, 24, 22, s_theme.card_alt, 4);
    lv_obj_align(s_bri_plus, LV_ALIGN_RIGHT_MID, -6, 0);
    lv_obj_set_clickable(s_bri_plus, true);
    lv_obj_add_event_cb(s_bri_plus, brightness_step_cb, LV_EVENT_CLICKED, (void *)(intptr_t)10);
    s_bri_plus_label = make_label(s_bri_plus, "+", &font_puhui_16_4, s_theme.text);
    lv_obj_align(s_bri_plus_label, LV_ALIGN_CENTER, 0, 0);

    s_theme_row = make_box(s_panel, row_x, theme_y, row_w, ROW_H, s_theme.card, 6);
    lv_obj_set_style_border_width(s_theme_row, 1, 0);
    lv_obj_set_clickable(s_theme_row, true);
    lv_obj_add_event_cb(s_theme_row, theme_click_cb, LV_EVENT_CLICKED, NULL);
    s_theme_label = make_label(s_theme_row, "主题", &font_puhui_16_4, s_theme.text);
    lv_obj_align(s_theme_label, LV_ALIGN_LEFT_MID, 8, 0);
    s_theme_value = make_label(s_theme_row, "深色", &font_puhui_16_4, s_theme.text);
    lv_obj_align(s_theme_value, LV_ALIGN_RIGHT_MID, -8, 0);

    s_photo_btn = make_box(s_panel, row_x, theme_y + ROW_H + 8, row_w, 54, s_theme.accent, 8);
    lv_obj_set_clickable(s_photo_btn, true);
    lv_obj_add_event_cb(s_photo_btn, photo_click_cb, LV_EVENT_CLICKED, NULL);
    s_photo_label = make_label(s_photo_btn, "拍照", &font_puhui_20_4, s_theme.accent_text);
    lv_obj_align(s_photo_label, LV_ALIGN_CENTER, 0, 0);
    s_photo_hint = make_label(s_panel, "点画面或此按钮拍照", &font_puhui_14_1, s_theme.muted);
    lv_obj_align(s_photo_hint, LV_ALIGN_BOTTOM_MID, 0, -6);

    s_bottom = make_box(s_screen, 0, BOTTOM_Y, UI_WIDTH, BOTTOM_H, s_theme.bar, 0);
    s_bottom_hint = make_label(s_bottom, "说“你好小智”后：打开灯 / 关灯 / 调亮屏幕 / 音量调大",
                               &font_puhui_14_1, s_theme.muted);
    lv_obj_align(s_bottom_hint, LV_ALIGN_CENTER, 0, 0);

    lv_screen_load(s_screen);
    apply_theme_locked();
}

esp_err_t esp_xiaozhi_chat_display_init(void)
{
    if (s_display_inited) {
        return ESP_OK;
    }

    fill_panel_black();

    if (!s_lvgl_inited) {
        lv_init();
        s_lvgl_inited = true;
    }
    if (!s_lvgl_port_inited) {
        lvgl_port_cfg_t port_cfg = ESP_LVGL_PORT_INIT_CONFIG();
        // 触摸/UI 任务高于摄像头预览任务（预览优先级 3），避免正在画摄像头画面时
        // 触摸事件长时间得不到处理；LVGL tick 从 50ms 改成 10ms，降低按键/坐标响应延迟。
        port_cfg.task_priority = 4;
        port_cfg.task_affinity = 1;
        port_cfg.task_stack = 8192;
        // 日志显示摄像头改用内部 DMA 后内部 RAM 仍有约 28~35KB 空闲，LVGL 栈放回内部
        // 可减小渲染耗时，避免预览任务长时间占着摄像头帧等待 LVGL 锁。
        port_cfg.task_stack_caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_DEFAULT;
        port_cfg.timer_period_ms = 10;
        ESP_ERROR_CHECK(lvgl_port_init(&port_cfg));
        s_lvgl_port_inited = true;
    }

    const lvgl_port_display_cfg_t display_cfg = {
        .io_handle = io_handle,
        .panel_handle = panel_handle,
        .control_handle = NULL,
        // 10 行缓冲：减少每次相机画面刷新的分块次数，降低 LVGL 渲染阻塞触摸处理的时间。
        .buffer_size = (uint32_t)(UI_WIDTH * 10),
        .double_buffer = false,
        .trans_size = 0,
        .hres = (uint32_t)UI_WIDTH,
        .vres = (uint32_t)UI_HEIGHT,
        .monochrome = false,
        .rotation = { .swap_xy = true, .mirror_x = true, .mirror_y = true },
        .color_format = LV_COLOR_FORMAT_RGB565,
        .flags = { .buff_dma = 1, .buff_spiram = 0, .sw_rotate = 0, .swap_bytes = 1, .full_refresh = 0, .direct_mode = 0 },
    };

    s_lv_disp = lvgl_port_add_disp(&display_cfg);
    if (s_lv_disp == NULL) {
        ESP_LOGE(TAG, "Failed to add LVGL display");
        return ESP_FAIL;
    }

    load_theme(true);

    size_t camera_bytes = (size_t)CAMERA_W * CAMERA_H * 2;
    s_camera_buf = heap_caps_aligned_calloc(32, 1, camera_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_camera_buf == NULL) {
        ESP_LOGE(TAG, "Failed to allocate camera image buffer");
        return ESP_ERR_NO_MEM;
    }
    memset(&s_camera_dsc, 0, sizeof(s_camera_dsc));
    s_camera_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_camera_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    s_camera_dsc.header.w = CAMERA_W;
    s_camera_dsc.header.h = CAMERA_H;
    s_camera_dsc.header.stride = CAMERA_W * 2;
    s_camera_dsc.data_size = (uint32_t)camera_bytes;
    s_camera_dsc.data = s_camera_buf;

    if (!ui_lock()) {
        ESP_LOGE(TAG, "Failed to lock LVGL for UI creation");
        return ESP_ERR_TIMEOUT;
    }
    create_ui_locked();
    ui_unlock();

    if (s_screen == NULL) {
        ESP_LOGE(TAG, "Failed to create UI screen");
        return ESP_FAIL;
    }

    if (touch_handle != NULL) {
        const lvgl_port_touch_cfg_t touch_cfg = {
            .disp = s_lv_disp,
            .handle = touch_handle,
        };
        if (lvgl_port_add_touch(&touch_cfg) == NULL) {
            ESP_LOGE(TAG, "Failed to register FT6x36 touch input");
        }
    } else {
        ESP_LOGW(TAG, "Touch handle is NULL; touch controls disabled");
    }

    s_display_inited = true;
    // 增量编译时 app descriptor 的 Compile time 不一定会刷新，用显式版本标记确认烧录版本。
    ESP_LOGI(TAG, "Build marker: camera/touch FreeRTOS r22 public-repo-clean 2026-12-18");
    ESP_LOGI(TAG, "Dashboard UI created");
    return ESP_OK;
}

esp_err_t esp_xiaozhi_chat_display_update_camera(const uint8_t *frame, int width, int height)
{
    if (!s_display_inited || s_camera_buf == NULL || frame == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (width != CAMERA_W || height != CAMERA_H) {
        return ESP_ERR_INVALID_SIZE;
    }
    if (!ui_lock()) {
        return ESP_ERR_TIMEOUT;
    }
    if (s_camera_msg_visible) {
        ui_unlock();
        return ESP_ERR_INVALID_STATE;
    }

    const uint16_t *src = (const uint16_t *)frame;
    uint16_t *dst = (uint16_t *)s_camera_buf;
    for (int y = 0; y < CAMERA_H; ++y) {
        const uint16_t *src_row = src + (size_t)y * CAMERA_W;
        uint16_t *dst_row = dst + (size_t)y * CAMERA_W;
        for (int x = 0; x < CAMERA_W; ++x) {
            int sx = CAMERA_MIRROR_X ? (CAMERA_W - 1 - x) : x;
            uint16_t be = src_row[sx];
            // 相机 RGB565 为高字节在前，LVGL 图像采用本机小端 RGB565。
            dst_row[x] = (uint16_t)((be >> 8) | (be << 8));
        }
    }

    if (s_camera_placeholder != NULL) {
        set_hidden(s_camera_placeholder, true);
    }
    if (s_camera_image != NULL) {
        lv_obj_invalidate(s_camera_image);
    }
    ui_unlock();
    return ESP_OK;
}

esp_err_t esp_xiaozhi_chat_display_camera_show_message(const char *title, const char *text, const char *hint)
{
    if (!s_display_inited || s_camera_msg == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!ui_lock()) {
        return ESP_ERR_TIMEOUT;
    }
    if (title != NULL) {
        lv_label_set_text(s_camera_msg_title, title);
    }
    if (text != NULL) {
        lv_label_set_text(s_camera_msg_text, text);
    }
    if (hint != NULL) {
        lv_label_set_text(s_camera_msg_hint, hint);
    }
    s_camera_msg_visible = true;
    set_hidden(s_camera_msg, false);
    lv_obj_invalidate(s_camera_msg);
    ui_unlock();
    return ESP_OK;
}

esp_err_t esp_xiaozhi_chat_display_camera_hide_message(void)
{
    if (!s_display_inited || s_camera_msg == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!ui_lock()) {
        return ESP_ERR_TIMEOUT;
    }
    s_camera_msg_visible = false;
    set_hidden(s_camera_msg, true);
    lv_obj_invalidate(s_camera_msg);
    if (s_camera_image != NULL) {
        lv_obj_invalidate(s_camera_image);
    }
    ui_unlock();
    return ESP_OK;
}

esp_err_t esp_xiaozhi_chat_display_set_led_state(bool on)
{
    if (!s_display_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!ui_lock()) {
        return ESP_ERR_TIMEOUT;
    }
    s_led_on = on;
    if (s_led_value != NULL) {
        lv_label_set_text(s_led_value, on ? "开" : "关");
        lv_obj_set_style_text_color(s_led_value, on ? s_theme.led_on : s_theme.muted, 0);
    }
    ui_unlock();
    return ESP_OK;
}

esp_err_t esp_xiaozhi_chat_display_get_width(int *width)
{
    if (width == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *width = UI_WIDTH;
    return ESP_OK;
}

esp_err_t esp_xiaozhi_chat_display_get_height(int *height)
{
    if (height == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *height = UI_HEIGHT;
    return ESP_OK;
}

esp_err_t esp_xiaozhi_chat_display_set_status(const char *status)
{
    if (status == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_display_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!ui_lock()) {
        return ESP_ERR_TIMEOUT;
    }

    const char *state = status;
    if (strcmp(status, "Connected") == 0) {
        s_online = true;
        state = "待机";
    } else if (strcmp(status, "Disconnected") == 0) {
        s_online = false;
        state = "离线";
    } else if (strcmp(status, "Listening...") == 0) {
        state = "监听中";
    } else if (strcmp(status, "Speaking...") == 0) {
        state = "说话中";
    } else if (strcmp(status, "Ready") == 0) {
        state = "待机";
    } else if (strcmp(status, "Goodbye") == 0) {
        state = "待机";
    } else if (strcmp(status, "Error") == 0 || strcmp(status, "Recorder Error") == 0) {
        state = "错误";
    }

    if (s_status != NULL) {
        char buffer[64];
        snprintf(buffer, sizeof(buffer), "[%s]", state != NULL ? state : "");
        lv_label_set_text(s_status, buffer);
    }
    refresh_wifi_label_locked();
    ui_unlock();
    return ESP_OK;
}

esp_err_t esp_xiaozhi_chat_display_set_subtitle(const char *subtitle)
{
    (void)subtitle;
    return ESP_OK;
}

esp_err_t esp_xiaozhi_chat_display_set_volume(int volume)
{
    if (volume < 0 || volume > 100) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_display_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!ui_lock()) {
        return ESP_ERR_TIMEOUT;
    }
    if (s_vol_value != NULL) {
        char buffer[8];
        snprintf(buffer, sizeof(buffer), "%d", volume);
        lv_label_set_text(s_vol_value, buffer);
    }
    ui_unlock();
    return ESP_OK;
}

esp_err_t esp_xiaozhi_chat_display_set_brightness(int brightness)
{
    if (brightness < 0 || brightness > 100) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_display_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!ui_lock()) {
        return ESP_ERR_TIMEOUT;
    }
    if (s_bri_value != NULL) {
        char buffer[8];
        snprintf(buffer, sizeof(buffer), "%d", brightness);
        lv_label_set_text(s_bri_value, buffer);
    }
    ui_unlock();

    esp_board_manager_adapter_set_lcd_backlight(brightness);
    return ESP_OK;
}

esp_err_t esp_xiaozhi_chat_display_set_notification(const char *notification, int duration_ms)
{
    (void)notification;
    (void)duration_ms;
    return ESP_OK;
}

esp_err_t esp_xiaozhi_chat_display_set_emotion(const char *emotion)
{
    (void)emotion;
    return ESP_OK;
}

esp_err_t esp_xiaozhi_chat_display_set_chat_message(const char *role, const char *content)
{
    (void)role;
    (void)content;
    return ESP_OK;
}

esp_err_t esp_xiaozhi_chat_display_set_icon(const char *icon)
{
    (void)icon;
    return ESP_OK;
}

esp_err_t esp_xiaozhi_chat_display_set_image(const void *image)
{
    (void)image;
    return ESP_OK;
}

esp_err_t esp_xiaozhi_chat_display_set_theme(const char *theme_name)
{
    if (theme_name == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_display_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    bool dark;
    if (strcmp(theme_name, "dark") == 0) {
        dark = true;
    } else if (strcmp(theme_name, "light") == 0) {
        dark = false;
    } else {
        return ESP_ERR_INVALID_ARG;
    }
    if (!ui_lock()) {
        return ESP_ERR_TIMEOUT;
    }
    load_theme(dark);
    apply_theme_locked();
    ui_unlock();
    return ESP_OK;
}
