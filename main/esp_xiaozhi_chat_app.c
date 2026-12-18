/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "driver/gpio.h"
#include "driver/temperature_sensor.h"
#include "esp_check.h"
#include "esp_err.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include <stdio.h>
#include <string.h>

#include "audio_processor.h"
#include "esp_board_manager_adapter.h"
#include "esp_codec_dev.h"
#include "esp_gmf_afe.h"
#include "esp_gmf_oal_mem.h"
#include "esp_gmf_oal_sys.h"
#include "esp_gmf_oal_thread.h"
#include "esp_jpeg_enc.h"
// #include "esp_board_manager_includes.h"

#include "esp_mcp_data.h"
#include "esp_mcp_engine.h"
#include "esp_mcp_property.h"
#include "esp_mcp_tool.h"
#include "esp_xiaozhi_camera.h"
#include "esp_xiaozhi_chat_app.h"
#include "esp_xiaozhi_chat_display.h"
#include "esp_xiaozhi_info.h"
#include "camera_preview.h"
#include "cJSON.h"
#include "wifi/wifi.h"

#include "lcd/dvp.h"

static char *TAG = "ESP_XIAOZHI_CHAT_APP";

#define VISION_DEFAULT_URL "http://api.xiaozhi.me/vision/explain"
#define VISION_DEFAULT_TOKEN "test-token"
#define APP_SETTINGS_NVS_NAMESPACE "app_settings"
/* 设置持久化开关：1=正常加载/保存 NVS 设置 */
#define APP_SETTINGS_ENABLE 1
/*
 * 实测浅色主题 + 高亮度时整机功耗/供电余量不足，FT6x36 会 I2C 失败。
 * 浅色主题下限制最大亮度；后续经实测确认可以在不触发 I2C 错误时调高。
 */
#define LIGHT_THEME_MAX_BRIGHTNESS 30

#define ESP_XIAOZHI_CHAT_APP_AUDIO_READ_ERROR_BACKOFF_MS 20
#define ESP_XIAOZHI_CHAT_APP_AUDIO_READ_ERROR_LOG_INTERVAL 50
#define ESP_XIAOZHI_CHAT_APP_AUDIO_READ_MAX_ERRORS 200
#define ESP_XIAOZHI_CHAT_APP_AUDIO_SEND_MAX_TRANSIENT_ERRORS 8

static int current_volume = 50;
static int current_brightness = 80;
static char current_theme[32] = "dark";
static bool current_led_on = false;
static int current_hue = 0;        // 0..360
static int current_saturation = 0; // 0..100
static int current_value = 0;      // 0..100
static int current_red = 0;        // 0..255
static int current_green = 0;      // 0..255
static int current_blue = 0;       // 0..255
static esp_xiaozhi_camera_handle_t *s_camera_explain = NULL;
static esp_codec_dev_handle_t s_play_dev = NULL;
static temperature_sensor_handle_t s_temp_sensor = NULL;
static bool s_chat_online = false; // 云端对话是否已连接：在线时命令交给云端 MCP，离线时才本地执行
static esp_xiaozhi_chat_handle_t s_chat_handle = 0;
static SemaphoreHandle_t s_camera_upload_lock = NULL;
static char s_last_vision_url[512];
static char s_last_vision_token[512];

static esp_err_t ensure_temp_sensor(void) {
    if (s_temp_sensor != NULL) {
        return ESP_OK;
    }
    temperature_sensor_config_t cfg = TEMPERATURE_SENSOR_CONFIG_DEFAULT(-10, 80);
    esp_err_t ret = temperature_sensor_install(&cfg, &s_temp_sensor);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Temperature sensor install failed: %s", esp_err_to_name(ret));
        return ret;
    }
    ret = temperature_sensor_enable(s_temp_sensor);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Temperature sensor enable failed: %s", esp_err_to_name(ret));
        temperature_sensor_uninstall(s_temp_sensor);
        s_temp_sensor = NULL;
    }
    return ret;
}

static int clamp_percent(int value) {
    if (value < 0) {
        return 0;
    }
    if (value > 100) {
        return 100;
    }
    return value;
}

static int clamp_u8(int value)
{
    if (value < 0) {
        return 0;
    }
    if (value > 255) {
        return 255;
    }
    return value;
}

/* 浅色主题下限制亮度，避免高亮度导致触摸 I2C 失败。 */
static int clamp_brightness_for_light_theme(int brightness)
{
    int limited = clamp_percent(brightness);
    if (strcmp(current_theme, "light") == 0 && limited > LIGHT_THEME_MAX_BRIGHTNESS) {
        return LIGHT_THEME_MAX_BRIGHTNESS;
    }
    return limited;
}

/*
 * 音量/亮度/主题/LED/HSV/RGB 存在 NVS 的 app_settings 命名空间。
 * 开机时先读入全局变量，再由显示、音频 codec 初始化使用；用户修改后保存。
 */
static void settings_load(void)
{
    if (!APP_SETTINGS_ENABLE) {
        return;
    }
    nvs_handle_t handle;
    esp_err_t err = nvs_open(APP_SETTINGS_NVS_NAMESPACE, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        ESP_LOGI(TAG, "No saved settings (%s), using defaults", esp_err_to_name(err));
        return;
    }

    int32_t value = 0;
    uint8_t flag = 0;
    size_t length = 0;
    char saved_theme[sizeof(current_theme)] = {0};

    if (nvs_get_i32(handle, "volume", &value) == ESP_OK) {
        current_volume = clamp_percent((int)value);
    }
    if (nvs_get_i32(handle, "brightness", &value) == ESP_OK) {
        current_brightness = clamp_percent((int)value);
    }
    length = sizeof(saved_theme);
    if (nvs_get_str(handle, "theme", saved_theme, &length) == ESP_OK) {
        if (strcmp(saved_theme, "dark") == 0 || strcmp(saved_theme, "light") == 0) {
            strlcpy(current_theme, saved_theme, sizeof(current_theme));
        } else {
            ESP_LOGW(TAG, "Ignoring invalid saved theme: %s", saved_theme);
        }
    }
    if (nvs_get_u8(handle, "led_on", &flag) == ESP_OK) {
        current_led_on = (flag != 0);
    }
    if (nvs_get_i32(handle, "hue", &value) == ESP_OK && value >= 0 && value <= 360) {
        current_hue = (int)value;
    }
    if (nvs_get_i32(handle, "sat", &value) == ESP_OK && value >= 0 && value <= 100) {
        current_saturation = (int)value;
    }
    if (nvs_get_i32(handle, "val", &value) == ESP_OK && value >= 0 && value <= 100) {
        current_value = (int)value;
    }
    if (nvs_get_i32(handle, "red", &value) == ESP_OK) {
        current_red = clamp_u8((int)value);
    }
    if (nvs_get_i32(handle, "green", &value) == ESP_OK) {
        current_green = clamp_u8((int)value);
    }
    if (nvs_get_i32(handle, "blue", &value) == ESP_OK) {
        current_blue = clamp_u8((int)value);
    }
    nvs_close(handle);
    int saved_brightness = current_brightness;
    current_brightness = clamp_brightness_for_light_theme(current_brightness);
    if (current_brightness != saved_brightness) {
        ESP_LOGW(TAG, "Saved light-theme brightness %d limited to %d",
                 saved_brightness, current_brightness);
    }
    ESP_LOGI(TAG, "Settings loaded: volume=%d brightness=%d theme=%s led=%d",
             current_volume, current_brightness, current_theme, current_led_on ? 1 : 0);
}

static TaskHandle_t s_settings_task = NULL;

static void settings_save_all(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(APP_SETTINGS_NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Open settings NVS failed: %s", esp_err_to_name(err));
        return;
    }
    err = nvs_set_i32(handle, "volume", current_volume);
    if (err == ESP_OK) {
        err = nvs_set_i32(handle, "brightness", current_brightness);
    }
    if (err == ESP_OK) {
        err = nvs_set_str(handle, "theme", current_theme);
    }
    if (err == ESP_OK) {
        err = nvs_set_u8(handle, "led_on", current_led_on ? 1 : 0);
    }
    if (err == ESP_OK) {
        err = nvs_set_i32(handle, "hue", current_hue);
    }
    if (err == ESP_OK) {
        err = nvs_set_i32(handle, "sat", current_saturation);
    }
    if (err == ESP_OK) {
        err = nvs_set_i32(handle, "val", current_value);
    }
    if (err == ESP_OK) {
        err = nvs_set_i32(handle, "red", current_red);
    }
    if (err == ESP_OK) {
        err = nvs_set_i32(handle, "green", current_green);
    }
    if (err == ESP_OK) {
        err = nvs_set_i32(handle, "blue", current_blue);
    }
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Save settings failed: %s", esp_err_to_name(err));
    }
}

/*
 * 面板的 MCP 回调/离线命令可能运行在 PSRAM 栈任务上，不能直接做 NVS 写；
 * 这里统一交给内部 RAM 栈的 settings 任务保存，顺便合并短时间内的连续调节。
 */
static void settings_writer_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        vTaskDelay(pdMS_TO_TICKS(200));
        (void)ulTaskNotifyTake(pdTRUE, 0);
        settings_save_all();
    }
}

static void settings_request_save(void)
{
    if (s_settings_task != NULL) {
        xTaskNotifyGive(s_settings_task);
    }
}

static void apply_led_state(bool on) {
    current_led_on = on;
    gpio_set_level(10, on ? 0 : 1); // GPIO10 低电平点亮
    esp_xiaozhi_chat_display_set_led_state(on);
    settings_request_save();
}

static void apply_volume(int volume) {
    current_volume = clamp_percent(volume);
    ESP_LOGI(TAG, "Volume set to: %d", current_volume);
    if (s_play_dev != NULL && esp_codec_dev_set_out_vol(s_play_dev, current_volume) != ESP_CODEC_DEV_OK) {
        ESP_LOGW(TAG, "Failed to apply output volume to codec device");
    }
    esp_xiaozhi_chat_display_set_volume(current_volume);
    settings_request_save();
}

static void apply_brightness(int brightness) {
    int requested_brightness = clamp_percent(brightness);
    current_brightness = clamp_brightness_for_light_theme(requested_brightness);
    if (current_brightness != requested_brightness) {
        ESP_LOGW(TAG, "Brightness limited to %d for light theme", current_brightness);
    }
    ESP_LOGI(TAG, "Brightness set to: %d", current_brightness);
    esp_xiaozhi_chat_display_set_brightness(current_brightness);
    settings_request_save();
}

static void apply_theme(const char *theme) {
    if (theme == NULL) {
        return;
    }
    if (strcmp(theme, "dark") != 0 && strcmp(theme, "light") != 0) {
        ESP_LOGW(TAG, "Unsupported theme: %s", theme);
        return;
    }
    if (strcmp(theme, "light") == 0 && current_brightness > LIGHT_THEME_MAX_BRIGHTNESS) {
        /* 先降低背光，再切换到浅色主题，避免切换瞬间出现高亮度 + 浅色组合。 */
        int old_brightness = current_brightness;
        current_brightness = LIGHT_THEME_MAX_BRIGHTNESS;
        ESP_LOGW(TAG, "Light theme: brightness %d limited to %d",
                 old_brightness, current_brightness);
        esp_xiaozhi_chat_display_set_brightness(current_brightness);
    }
    strlcpy(current_theme, theme, sizeof(current_theme));
    ESP_LOGI(TAG, "Theme set to: %s", current_theme);
    esp_xiaozhi_chat_display_set_theme(current_theme);
    settings_request_save();
}

void esp_xiaozhi_chat_app_toggle_led(void) {
    apply_led_state(!current_led_on);
}

void esp_xiaozhi_chat_app_adjust_volume(int delta) {
    apply_volume(current_volume + delta);
}

void esp_xiaozhi_chat_app_adjust_brightness(int delta) {
    apply_brightness(current_brightness + delta);
}

void esp_xiaozhi_chat_app_toggle_theme(void) {
    apply_theme(strcmp(current_theme, "dark") == 0 ? "light" : "dark");
}

esp_err_t esp_xiaozhi_chat_app_start_wifi_provisioning(void)
{
    ESP_LOGW(TAG, "Starting Wi-Fi provisioning");
    (void)esp_xiaozhi_chat_display_set_status("Disconnected");
    esp_xiaozhi_chat_display_camera_show_message("配网模式",
                                                 "热点：" WIFI_PROV_AP_SSID "\n密码：" WIFI_PROV_AP_PASSWORD
                                                 "\n浏览器：" WIFI_PROV_AP_URL,
                                                 "保存后自动重启");
    esp_err_t ret = wifi_start_provisioning();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi provisioning failed: %s", esp_err_to_name(ret));
        esp_xiaozhi_chat_display_camera_show_message("配网启动失败", "请重启设备后重试", "");
    }
    return ret;
}

static esp_err_t init_camera_explain_if_needed(void) {
    if (s_camera_explain != NULL) {
        return ESP_OK;
    }

    esp_err_t ret = camera_dvp_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to init camera: %s", esp_err_to_name(ret));
        return ret;
    }

    esp_xiaozhi_camera_config_t camera_config = {
        .explain_url = NULL,
        .explain_token = NULL,
    };
    ret = esp_xiaozhi_camera_create(&camera_config, &s_camera_explain);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to create camera explain client: %s", esp_err_to_name(ret));
    }
    return ret;
}

static esp_err_t camera_frame_to_jpeg(const camera_fb_t *fb, uint8_t **out_buf, size_t *out_len) {
    if (fb == NULL || out_buf == NULL || out_len == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_buf = NULL;
    *out_len = 0;

    if (fb->format != PIXFORMAT_RGB565) {
        ESP_LOGE(TAG, "Unsupported camera pixel format: %d", fb->format);
        return ESP_ERR_NOT_SUPPORTED;
    }

    size_t in_size = (size_t)fb->width * fb->height * 2;
    if (fb->len < in_size) {
        ESP_LOGE(TAG, "Camera frame too small: %zu < %zu", fb->len, in_size);
        return ESP_ERR_INVALID_SIZE;
    }

    // esp_new_jpeg 要求输入 16 字节对齐，且 QVGA RGB565 约 150KB，放 PSRAM
    uint8_t *aligned = heap_caps_aligned_calloc(16, 1, in_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (aligned == NULL) {
        aligned = heap_caps_aligned_calloc(16, 1, in_size, MALLOC_CAP_8BIT);
    }
    if (aligned == NULL) {
        ESP_LOGE(TAG, "Failed to allocate camera input buffer");
        return ESP_ERR_NO_MEM;
    }
    memcpy(aligned, fb->buf, in_size);

    const int jpeg_buf_size = 64 * 1024;
    uint8_t *jpeg = heap_caps_calloc(1, jpeg_buf_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (jpeg == NULL) {
        jpeg = heap_caps_calloc(1, jpeg_buf_size, MALLOC_CAP_8BIT);
    }
    if (jpeg == NULL) {
        heap_caps_free(aligned);
        ESP_LOGE(TAG, "Failed to allocate JPEG output buffer");
        return ESP_ERR_NO_MEM;
    }

    jpeg_enc_config_t cfg = DEFAULT_JPEG_ENC_CONFIG();
    cfg.width = fb->width;
    cfg.height = fb->height;
    cfg.src_type = JPEG_PIXEL_FORMAT_RGB565_BE; // GC0308 RGB565 为高字节在前
    cfg.subsampling = JPEG_SUBSAMPLE_420;
    cfg.quality = 60;
    cfg.rotate = JPEG_ROTATE_0D;
    cfg.task_enable = false;

    jpeg_enc_handle_t enc = NULL;
    jpeg_error_t jerr = jpeg_enc_open(&cfg, &enc);
    if (jerr != JPEG_ERR_OK) {
        ESP_LOGE(TAG, "JPEG encoder open failed: %d", jerr);
        heap_caps_free(jpeg);
        heap_caps_free(aligned);
        return ESP_FAIL;
    }

    int jpeg_len = 0;
    jerr = jpeg_enc_process(enc, aligned, (int)in_size, jpeg, jpeg_buf_size, &jpeg_len);
    jpeg_enc_close(enc);
    heap_caps_free(aligned);

    if (jerr != JPEG_ERR_OK || jpeg_len <= 0 || jpeg_len > jpeg_buf_size) {
        ESP_LOGE(TAG, "JPEG encode failed: %d, len=%d", jerr, jpeg_len);
        heap_caps_free(jpeg);
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "RGB565 %dx%d encoded to JPEG %d bytes", fb->width, fb->height, jpeg_len);
    *out_buf = jpeg;
    *out_len = (size_t)jpeg_len;
    return ESP_OK;
}

static esp_err_t camera_take_photo_fail(esp_mcp_tool_result_t *result, const char *message) {
    ESP_LOGE(TAG, "%s", message);
    if (result != NULL) {
        (void)esp_mcp_tool_result_set_is_error(result, true);
        (void)esp_mcp_tool_result_add_text(result, message);
    }
    return ESP_OK;
}

/*
 * 视觉服务返回：{"success":true,"filename":"...","text":"..."}。
 * 本地触摸拍照只把 text 字段交给结果界面；如果不是 JSON 或没有 text，
 * 保留原始响应，避免把调试信息/错误信息弄丢。
 */
static char *camera_extract_vision_text(char *response)
{
    if (response == NULL || response[0] == '\0') {
        return response;
    }
    cJSON *root = cJSON_Parse(response);
    if (root == NULL) {
        return response;
    }
    cJSON *text_item = cJSON_GetObjectItemCaseSensitive(root, "text");
    if (!cJSON_IsString(text_item) || text_item->valuestring == NULL ||
        text_item->valuestring[0] == '\0') {
        cJSON_Delete(root);
        return response;
    }

    const size_t text_len = strlen(text_item->valuestring);
    char *text = heap_caps_malloc(text_len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (text == NULL) {
        text = heap_caps_malloc(text_len + 1, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (text == NULL) {
        cJSON_Delete(root);
        return response;
    }

    memcpy(text, text_item->valuestring, text_len + 1);
    cJSON_Delete(root);
    heap_caps_free(response);
    return text;
}

// 抓一帧 -> 软件 JPEG -> 调用视觉解释服务。调用方必须持有 s_camera_upload_lock。
static esp_err_t camera_capture_and_explain_locked(const char *url, const char *token,
                                                   const char *question, char **out_response)
{
    if (out_response == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_response = NULL;
    if (url == NULL || url[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    if (question == NULL) {
        question = "请用中文简要描述这张照片的内容。";
    }

    // 只打印 endpoint 本身，去掉可能存在的 query 参数，便于确认连接的是哪个主机。
    char url_for_log[256];
    strlcpy(url_for_log, url, sizeof(url_for_log));
    char *query = strchr(url_for_log, '?');
    if (query != NULL) {
        *query = '\0';
    }
    ESP_LOGI(TAG, "Camera vision URL: %s", url_for_log);

    ESP_LOGI(TAG, "Camera capture start: stack_free=%u internal_free=%u psram_free=%u",
             (unsigned)uxTaskGetStackHighWaterMark(NULL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));

    esp_err_t ret = init_camera_explain_if_needed();
    if (ret != ESP_OK) {
        return ret;
    }

    ret = esp_xiaozhi_camera_set_explain_url(s_camera_explain, url, token);
    if (ret != ESP_OK) {
        return ret;
    }

    camera_fb_t *frame_buffer = NULL;
    for (int attempt = 0; attempt < 4 && frame_buffer == NULL; attempt++) {
        frame_buffer = camera_dvp_fb_get();
        if (frame_buffer == NULL) {
            ESP_LOGW(TAG, "Camera capture attempt %d failed", attempt + 1);
        }
    }
    if (frame_buffer == NULL) {
        // 取帧本身失败，HTTP 视觉请求还没有开始；不要和服务器超时混用错误码。
        return ESP_ERR_NOT_FOUND;
    }

    uint8_t *jpeg_owned = NULL;
    const uint8_t *jpeg_data = NULL;
    size_t jpeg_len = 0;

    if (frame_buffer->format == PIXFORMAT_JPEG) {
        jpeg_data = frame_buffer->buf;
        jpeg_len = frame_buffer->len;
    } else {
        ret = camera_frame_to_jpeg(frame_buffer, &jpeg_owned, &jpeg_len);
        if (ret != ESP_OK) {
            camera_dvp_fb_return(frame_buffer);
            return ESP_FAIL;
        }
        jpeg_data = jpeg_owned;
        // RGB565 已经编码完成，尽早归还帧缓冲，减少对预览任务的影响。
        camera_dvp_fb_return(frame_buffer);
        frame_buffer = NULL;
        ESP_LOGI(TAG, "Camera JPEG ready: stack_free=%u internal_free=%u psram_free=%u",
                 (unsigned)uxTaskGetStackHighWaterMark(NULL),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    }

    esp_xiaozhi_camera_frame_t frame = {
        .data = jpeg_data,
        .len = jpeg_len,
    };

    // 响应文本可能较长，优先放 PSRAM，避免挤压内部 RAM。
    char *response = heap_caps_calloc(1, 4096, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (response == NULL) {
        response = heap_caps_calloc(1, 4096, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (response == NULL) {
        if (frame_buffer != NULL) {
            camera_dvp_fb_return(frame_buffer);
        }
        if (jpeg_owned != NULL) {
            heap_caps_free(jpeg_owned);
        }
        return ESP_ERR_NO_MEM;
    }

    size_t response_len = 0;
    ret = esp_xiaozhi_camera_explain(s_camera_explain, &frame, question, response, 4096, &response_len);
    if (frame_buffer != NULL) {
        camera_dvp_fb_return(frame_buffer);
    }
    if (jpeg_owned != NULL) {
        heap_caps_free(jpeg_owned);
    }
    ESP_LOGI(TAG, "Camera explain done: stack_free=%u internal_free=%u",
             (unsigned)uxTaskGetStackHighWaterMark(NULL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));

    if (ret != ESP_OK || response_len == 0 || response[0] == '\0') {
        heap_caps_free(response);
        return ret != ESP_OK ? ret : ESP_FAIL;
    }

    *out_response = response;
    return ESP_OK;
}

static esp_err_t camera_take_photo_callback(const esp_mcp_property_list_t *properties,
                                            const esp_mcp_request_context_t *request,
                                            esp_mcp_tool_result_t *result,
                                            void *user_ctx) {
    esp_xiaozhi_chat_app_t *xiaozhi_chat_app = (esp_xiaozhi_chat_app_t *)user_ctx;
    ESP_LOGI(TAG, "Camera tool start: stack_free=%u internal_free=%u psram_free=%u",
             (unsigned)uxTaskGetStackHighWaterMark(NULL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    const char *question =
        properties != NULL ? esp_mcp_property_list_get_property_string(properties, "question") : NULL;
    if (question == NULL) {
        question = "What is in this image?";
    }

    char url[512] = {0};
    char token[512] = {0};
    esp_err_t ret = ESP_ERR_INVALID_STATE;
    if (xiaozhi_chat_app != NULL && xiaozhi_chat_app->chat != 0) {
        ret = esp_xiaozhi_chat_get_request_vision(xiaozhi_chat_app->chat, request, url, sizeof(url), token,
                                                  sizeof(token));
    }

    bool modern_request = (request != NULL && request->protocol_version != NULL &&
                           strcmp(request->protocol_version, "2026-07-28") == 0);
    if (ret != ESP_OK) {
        if (modern_request) {
            // 新版协议不允许回退到旧端点，直接报错让云端刷新视觉端点
            return camera_take_photo_fail(result, "Vision endpoint is not available in this request");
        }
        // 旧协议兜底：使用 MCP 工具属性里的 url/token
        const char *property_url =
            properties != NULL ? esp_mcp_property_list_get_property_string(properties, "url") : NULL;
        const char *property_token =
            properties != NULL ? esp_mcp_property_list_get_property_string(properties, "token") : NULL;
        if (property_url == NULL || property_url[0] == '\0') {
            return camera_take_photo_fail(result, "Missing vision url");
        }
        strlcpy(url, property_url, sizeof(url));
        if (property_token != NULL) {
            strlcpy(token, property_token, sizeof(token));
        }
        ESP_LOGI(TAG, "Camera vision endpoint from tool properties");
    } else {
        ESP_LOGI(TAG, "Camera vision endpoint from chat");
    }
    ESP_LOGI(TAG, "Camera vision protocol: %s", strncmp(url, "https://", 8) == 0 ? "https" : "http");

    if (s_camera_upload_lock == NULL) {
        return camera_take_photo_fail(result, "Camera service is not ready");
    }
    if (xSemaphoreTake(s_camera_upload_lock, portMAX_DELAY) != pdTRUE) {
        return camera_take_photo_fail(result, "Camera is busy");
    }

    // 记录最近一次云端下发的视觉端点，触摸拍照在旧协议没有视觉端点时可以使用它。
    strlcpy(s_last_vision_url, url, sizeof(s_last_vision_url));
    strlcpy(s_last_vision_token, token, sizeof(s_last_vision_token));

    char *response = NULL;
    ret = camera_capture_and_explain_locked(url, token, question, &response);
    xSemaphoreGive(s_camera_upload_lock);

    if (ret != ESP_OK || response == NULL) {
        if (response != NULL) {
            heap_caps_free(response);
        }
        char message[128];
        snprintf(message, sizeof(message), "Failed to capture or explain photo: %s", esp_err_to_name(ret));
        return camera_take_photo_fail(result, message);
    }

    // 云端工具只应把识别文本交给上层，避免把视觉服务的原始 JSON 再交给云端/语音播报。
    response = camera_extract_vision_text(response);
    ret = esp_mcp_tool_result_add_text(result, response);
    heap_caps_free(response);
    return ret;
}

esp_err_t esp_xiaozhi_chat_app_capture_explain_local(const char *question, char **out_text)
{
    if (out_text == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_text = NULL;
    if (s_camera_upload_lock == NULL || s_chat_handle == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_camera_upload_lock, pdMS_TO_TICKS(15000)) != pdTRUE) {
        // 另一个云端/触摸拍照正在占用上传锁，与视觉服务器网络超时无关。
        return ESP_ERR_NOT_FINISHED;
    }

    char url[512] = {0};
    char token[512] = {0};
    esp_err_t ret = ESP_ERR_INVALID_STATE;
    if (s_chat_handle != 0) {
        ret = esp_xiaozhi_chat_get_vision_explain(s_chat_handle, url, sizeof(url), token, sizeof(token));
    }
    if (ret == ESP_OK && url[0] != '\0') {
        ESP_LOGI(TAG, "Local vision endpoint from chat");
    } else if (s_last_vision_url[0] != '\0') {
        strlcpy(url, s_last_vision_url, sizeof(url));
        strlcpy(token, s_last_vision_token, sizeof(token));
        ret = ESP_OK;
        ESP_LOGI(TAG, "Local vision endpoint from cached cloud request");
    } else {
        // 旧协议没有下发视觉端点时，退回 MCP 工具定义里的默认端点；失败时用户会看到“识别失败”。
        strlcpy(url, VISION_DEFAULT_URL, sizeof(url));
        strlcpy(token, VISION_DEFAULT_TOKEN, sizeof(token));
        ESP_LOGW(TAG, "Local vision endpoint unavailable (%s), using default endpoint", esp_err_to_name(ret));
        ret = ESP_OK;
    }
    ESP_LOGI(TAG, "Local vision protocol: %s", strncmp(url, "https://", 8) == 0 ? "https" : "http");

    if (question == NULL) {
        question = "请用中文简要描述这张照片的内容。";
    }
    ESP_LOGI(TAG, "Local camera capture start: stack_free=%u internal_free=%u psram_free=%u",
             (unsigned)uxTaskGetStackHighWaterMark(NULL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    ret = camera_capture_and_explain_locked(url, token, question, out_text);
    if (ret == ESP_OK && out_text != NULL) {
        *out_text = camera_extract_vision_text(*out_text);
    }
    xSemaphoreGive(s_camera_upload_lock);
    ESP_LOGI(TAG, "Local camera capture done: %s", esp_err_to_name(ret));
    return ret;
}

// 开灯
static esp_mcp_value_t turn_on_light_callback(const esp_mcp_property_list_t *properties) {
    apply_led_state(true);
    return esp_mcp_value_create_bool(true);
}

// 关灯
static esp_mcp_value_t turn_off_light_callback(const esp_mcp_property_list_t *properties) {
    apply_led_state(false);
    return esp_mcp_value_create_bool(true);
}

static esp_mcp_value_t get_device_status_callback(const esp_mcp_property_list_t *properties) {
    ESP_LOGI(TAG, "get_device_status_callback called");

    cJSON *status = cJSON_CreateObject();
    if (!status) {
        ESP_LOGE(TAG, "Failed to create status object");
        return esp_mcp_value_create_bool(false);
    }

    cJSON *audio = cJSON_CreateObject();
    if (!audio) {
        ESP_LOGE(TAG, "Failed to create audio object");
        cJSON_Delete(status);
        return esp_mcp_value_create_bool(false);
    }

    cJSON *screen = cJSON_CreateObject();
    if (!screen) {
        ESP_LOGE(TAG, "Failed to create screen object");
        cJSON_Delete(audio);
        cJSON_Delete(status);
        return esp_mcp_value_create_bool(false);
    }

    cJSON *volume_item = cJSON_CreateNumber(current_volume);
    if (!volume_item) {
        ESP_LOGE(TAG, "Failed to create volume item");
        cJSON_Delete(screen);
        cJSON_Delete(audio);
        cJSON_Delete(status);
        return esp_mcp_value_create_bool(false);
    }
    cJSON_AddItemToObject(audio, "volume", volume_item);
    cJSON_AddItemToObject(status, "audio", audio);

    cJSON *brightness_item = cJSON_CreateNumber(current_brightness);
    if (!brightness_item) {
        ESP_LOGE(TAG, "Failed to create brightness item");
        cJSON_Delete(screen);
        cJSON_Delete(status);
        return esp_mcp_value_create_bool(false);
    }
    cJSON_AddItemToObject(screen, "brightness", brightness_item);

    cJSON *theme_item = cJSON_CreateString(current_theme);
    if (!theme_item) {
        ESP_LOGE(TAG, "Failed to create theme item");
        cJSON_Delete(screen);
        cJSON_Delete(status);
        return esp_mcp_value_create_bool(false);
    }
    cJSON_AddItemToObject(screen, "theme", theme_item);
    cJSON_AddItemToObject(status, "screen", screen);

    cJSON *system = cJSON_CreateObject();
    if (!system) {
        ESP_LOGE(TAG, "Failed to create system object");
        cJSON_Delete(status);
        return esp_mcp_value_create_bool(false);
    }

    int rssi = 0;
    wifi_ap_record_t ap_info;
    if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
        rssi = ap_info.rssi;
    }

    char ip_str[16] = "0.0.0.0";
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif) {
        esp_netif_ip_info_t ip_info;
        if (esp_netif_get_ip_info(netif, &ip_info) == ESP_OK) {
            esp_ip4addr_ntoa(&ip_info.ip, ip_str, sizeof(ip_str));
        }
    }

    float chip_temp_c = 0.0f;
    bool temp_valid = false;
    if (ensure_temp_sensor() == ESP_OK &&
        temperature_sensor_get_celsius(s_temp_sensor, &chip_temp_c) == ESP_OK) {
        temp_valid = true;
    }

    cJSON_AddNumberToObject(system, "uptime_s", (double)(esp_timer_get_time() / 1000000));
    cJSON_AddNumberToObject(system, "free_heap", (double)esp_get_free_heap_size());
    cJSON_AddNumberToObject(system, "free_internal", (double)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(system, "free_psram", (double)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    cJSON_AddBoolToObject(system, "chip_temp_valid", temp_valid);
    cJSON_AddNumberToObject(system, "chip_temp_c", (double)chip_temp_c);
    cJSON_AddItemToObject(status, "system", system);

    cJSON *network = cJSON_CreateObject();
    if (!network) {
        ESP_LOGE(TAG, "Failed to create network object");
        cJSON_Delete(status);
        return esp_mcp_value_create_bool(false);
    }
    cJSON_AddNumberToObject(network, "wifi_rssi", rssi);
    cJSON_AddStringToObject(network, "ip", ip_str);
    cJSON_AddItemToObject(status, "network", network);

    char *json_string = cJSON_Print(status);
    cJSON_Delete(status);

    if (!json_string) {
        ESP_LOGE(TAG, "Failed to print JSON string");
        return esp_mcp_value_create_bool(false);
    }

    esp_mcp_value_t result = esp_mcp_value_create_string(json_string);
    free(json_string);

    if (result.type == ESP_MCP_VALUE_TYPE_INVALID) {
        ESP_LOGE(TAG, "Failed to create string value for device status");
        return esp_mcp_value_create_bool(false);
    }

    return result;
}

static esp_mcp_value_t set_volume_callback(const esp_mcp_property_list_t *properties) {
    int volume = esp_mcp_property_list_get_property_int(properties, "volume");
    if (volume < 0 || volume > 100) {
        ESP_LOGE(TAG, "Invalid volume value: %d", volume);
        return esp_mcp_value_create_bool(false);
    }

    apply_volume(volume);

    return esp_mcp_value_create_bool(true);
}

static esp_mcp_value_t set_brightness_callback(const esp_mcp_property_list_t *properties) {
    int brightness = esp_mcp_property_list_get_property_int(properties, "brightness");
    if (brightness < 0 || brightness > 100) {
        ESP_LOGE(TAG, "Invalid brightness value: %d", brightness);
        return esp_mcp_value_create_bool(false);
    }

    apply_brightness(brightness);

    return esp_mcp_value_create_bool(true);
}

static esp_mcp_value_t set_theme_callback(const esp_mcp_property_list_t *properties) {
    const char *theme = esp_mcp_property_list_get_property_string(properties, "theme");
    if (!theme) {
        ESP_LOGE(TAG, "Failed to get theme");
        return esp_mcp_value_create_bool(false);
    }

    if (strcmp(theme, "dark") != 0 && strcmp(theme, "light") != 0) {
        ESP_LOGE(TAG, "Unsupported theme: %s", theme);
        return esp_mcp_value_create_bool(false);
    }
    apply_theme(theme);

    return esp_mcp_value_create_bool(true);
}

static esp_mcp_value_t set_hsv_callback(const esp_mcp_property_list_t *properties) {
    const char *hsv = esp_mcp_property_list_get_property_array(properties, "HSV");
    if (!hsv) {
        ESP_LOGE(TAG, "Failed to get HSV");
        return esp_mcp_value_create_bool(false);
    }

    ESP_LOGI(TAG, "HSV set to: %s", hsv);
    cJSON *hsv_json = cJSON_Parse(hsv);
    if (!hsv_json) {
        ESP_LOGE(TAG, "Invalid HSV value: %s", hsv);
        return esp_mcp_value_create_bool(false);
    }

    if (!cJSON_IsArray(hsv_json)) {
        ESP_LOGE(TAG, "Invalid HSV value (expect JSON array): %s", hsv);
        cJSON_Delete(hsv_json);
        return esp_mcp_value_create_bool(false);
    }

    int size = cJSON_GetArraySize(hsv_json);
    if (size <= 0 || size > 3) {
        ESP_LOGE(TAG, "Invalid HSV array size=%d (expect 1..3): %s", size, hsv);
        cJSON_Delete(hsv_json);
        return esp_mcp_value_create_bool(false);
    }

    int hue = current_hue;
    int saturation = current_saturation;
    int value = current_value;

    cJSON *h_item = cJSON_GetArrayItem(hsv_json, 0);
    if (h_item && !cJSON_IsNull(h_item)) {
        if (!cJSON_IsNumber(h_item)) {
            ESP_LOGE(TAG, "Invalid HSV[0] type (expect number or null): %s", hsv);
            cJSON_Delete(hsv_json);
            return esp_mcp_value_create_bool(false);
        }
        hue = h_item->valueint;
    }

    cJSON *s_item = (size >= 2) ? cJSON_GetArrayItem(hsv_json, 1) : NULL;
    if (s_item && !cJSON_IsNull(s_item)) {
        if (!cJSON_IsNumber(s_item)) {
            ESP_LOGE(TAG, "Invalid HSV[1] type (expect number or null): %s", hsv);
            cJSON_Delete(hsv_json);
            return esp_mcp_value_create_bool(false);
        }
        saturation = s_item->valueint;
    }

    cJSON *v_item = (size >= 3) ? cJSON_GetArrayItem(hsv_json, 2) : NULL;
    if (v_item && !cJSON_IsNull(v_item)) {
        if (!cJSON_IsNumber(v_item)) {
            ESP_LOGE(TAG, "Invalid HSV[2] type (expect number or null): %s", hsv);
            cJSON_Delete(hsv_json);
            return esp_mcp_value_create_bool(false);
        }
        value = v_item->valueint;
    }
    cJSON_Delete(hsv_json);

    if (hue < 0 || hue > 360 || saturation < 0 || saturation > 100 || value < 0 || value > 100) {
        ESP_LOGE(TAG, "HSV out of range: hue=%d saturation=%d value=%d (expect hue 0-360, sat/val 0-100)", hue,
                 saturation, value);
        return esp_mcp_value_create_bool(false);
    }

    current_hue = hue;
    current_saturation = saturation;
    current_value = value;
    settings_request_save();

    ESP_LOGI(TAG, "HSV set to: hue: %d, saturation: %d, value: %d", hue, saturation, value);
    return esp_mcp_value_create_bool(true);
}

static esp_mcp_value_t set_rgb_callback(const esp_mcp_property_list_t *properties) {
    const char *rgb = esp_mcp_property_list_get_property_object(properties, "RGB");
    if (!rgb) {
        ESP_LOGE(TAG, "Failed to get RGB");
        return esp_mcp_value_create_bool(false);
    }

    ESP_LOGI(TAG, "RGB set to: %s", rgb);
    cJSON *rgb_json = cJSON_Parse(rgb);
    if (!rgb_json) {
        ESP_LOGE(TAG, "Invalid RGB value: %s", rgb);
        return esp_mcp_value_create_bool(false);
    }

    if (!cJSON_IsObject(rgb_json)) {
        ESP_LOGE(TAG, "Invalid RGB value (expect JSON object): %s", rgb);
        cJSON_Delete(rgb_json);
        return esp_mcp_value_create_bool(false);
    }

    int red = current_red;
    int green = current_green;
    int blue = current_blue;
    bool updated = false;

    cJSON *r_item = cJSON_GetObjectItem(rgb_json, "red");
    if (r_item && !cJSON_IsNull(r_item)) {
        if (!cJSON_IsNumber(r_item)) {
            ESP_LOGE(TAG, "Invalid RGB.red type (expect number or null): %s", rgb);
            cJSON_Delete(rgb_json);
            return esp_mcp_value_create_bool(false);
        }
        red = r_item->valueint;
        updated = true;
    }

    cJSON *g_item = cJSON_GetObjectItem(rgb_json, "green");
    if (g_item && !cJSON_IsNull(g_item)) {
        if (!cJSON_IsNumber(g_item)) {
            ESP_LOGE(TAG, "Invalid RGB.green type (expect number or null): %s", rgb);
            cJSON_Delete(rgb_json);
            return esp_mcp_value_create_bool(false);
        }
        green = g_item->valueint;
        updated = true;
    }

    cJSON *b_item = cJSON_GetObjectItem(rgb_json, "blue");
    if (b_item && !cJSON_IsNull(b_item)) {
        if (!cJSON_IsNumber(b_item)) {
            ESP_LOGE(TAG, "Invalid RGB.blue type (expect number or null): %s", rgb);
            cJSON_Delete(rgb_json);
            return esp_mcp_value_create_bool(false);
        }
        blue = b_item->valueint;
        updated = true;
    }
    cJSON_Delete(rgb_json);

    if (!updated) {
        ESP_LOGE(TAG, "No RGB fields provided (expect at least one of red/green/blue): %s", rgb);
        return esp_mcp_value_create_bool(false);
    }

    if (red < 0 || red > 255 || green < 0 || green > 255 || blue < 0 || blue > 255) {
        ESP_LOGE(TAG, "RGB out of range: red=%d green=%d blue=%d (expect 0-255)", red, green, blue);
        return esp_mcp_value_create_bool(false);
    }

    current_red = red;
    current_green = green;
    current_blue = blue;
    settings_request_save();

    ESP_LOGI(TAG, "RGB set to: red: %d, green: %d, blue: %d", red, green, blue);
    return esp_mcp_value_create_bool(true);
}

static void esp_xiaozhi_chat_app_audio_error(esp_err_t error) {
    if (error == ESP_OK) {
        return;
    }
    /* 关闭会话时音频通道可能已先关闭，发送返回 INVALID_STATE 属于正常竞态，不应当显示错误。 */
    if (error == ESP_ERR_INVALID_STATE) {
        ESP_LOGD(TAG, "Audio channel already closed");
        return;
    }
    /* Transient failures (mutex timeout, UDP backpressure): log only, no UI error */
    if (error == ESP_ERR_TIMEOUT || error == ESP_FAIL) {
        ESP_LOGW(TAG, "Send audio transient: %s", esp_err_to_name(error));
        return;
    }
    ESP_LOGE(TAG, "Failed to send audio data: %s", esp_err_to_name(error));
    esp_xiaozhi_chat_display_set_status("Error");
    esp_xiaozhi_chat_display_set_notification("Error", 2000);
    esp_xiaozhi_chat_display_set_emotion("sad");
}

static void esp_xiaozhi_chat_app_audio_event(esp_xiaozhi_chat_event_t event, void *event_data, void *ctx) {
    switch (event) {
        case ESP_XIAOZHI_CHAT_EVENT_CHAT_SPEECH_STARTED:
            ESP_LOGI(TAG, "chat start");
            esp_xiaozhi_chat_display_set_status("Speaking...");
            esp_xiaozhi_chat_display_set_emotion("thinking");
            break;
        case ESP_XIAOZHI_CHAT_EVENT_CHAT_SPEECH_STOPPED:
            ESP_LOGI(TAG, "chat stop");
            esp_xiaozhi_chat_display_set_status("Ready");
            esp_xiaozhi_chat_display_set_emotion("neutral");
            break;
        case ESP_XIAOZHI_CHAT_EVENT_CHAT_TTS_STATE: {
            esp_xiaozhi_chat_tts_state_t *tts = (esp_xiaozhi_chat_tts_state_t *)event_data;
            if (tts) {
                if (tts->state == ESP_XIAOZHI_CHAT_TTS_STATE_START) {
                    esp_xiaozhi_chat_display_set_status("Speaking...");
                    esp_xiaozhi_chat_display_set_emotion("thinking");
                } else if (tts->state == ESP_XIAOZHI_CHAT_TTS_STATE_STOP) {
                    esp_xiaozhi_chat_display_set_status("Ready");
                    esp_xiaozhi_chat_display_set_emotion("neutral");
                }
                /* SENTENCE_START: CHAT_TEXT is also emitted, UI updated there */
            }
            break;
        }
        case ESP_XIAOZHI_CHAT_EVENT_CHAT_SYSTEM_CMD:
            if (event_data && strcmp((const char *)event_data, "reboot") == 0) {
                ESP_LOGI(TAG, "System command reboot, restarting");
                esp_restart();
            }
            break;
        case ESP_XIAOZHI_CHAT_EVENT_CHAT_TEXT: {
            esp_xiaozhi_chat_text_data_t *text_data = (esp_xiaozhi_chat_text_data_t *)event_data;
            if (text_data && text_data->text) {
                const char *role_str = (text_data->role == ESP_XIAOZHI_CHAT_TEXT_ROLE_USER) ? "user" : "assistant";
                esp_xiaozhi_chat_display_set_chat_message(role_str, text_data->text);
            }
            break;
        }
        case ESP_XIAOZHI_CHAT_EVENT_CHAT_EMOJI:
            esp_xiaozhi_chat_display_set_emotion((char *)event_data);
            break;
        case ESP_XIAOZHI_CHAT_EVENT_CHAT_ERROR: {
            esp_xiaozhi_chat_error_info_t *info = (esp_xiaozhi_chat_error_info_t *)event_data;
            if (info) {
                ESP_LOGE(TAG, "chat error: %s (source: %s)", esp_err_to_name(info->code),
                         info->source ? info->source : "");
            } else {
                ESP_LOGE(TAG, "chat error: unknown");
            }
            esp_xiaozhi_chat_display_set_status("Error");
            esp_xiaozhi_chat_display_set_notification("Error", 2000);
            esp_xiaozhi_chat_display_set_emotion("sad");
            break;
        }
        default:
            break;
    }
}

static void esp_xiaozhi_chat_app_audio_data(const uint8_t *data, int len, void *ctx) {
    audio_feeder_feed_data((uint8_t *)data, len);
}

static void esp_xiaozhi_chat_app_event(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data) {
    esp_xiaozhi_chat_app_t *xiaozhi_chat_app = (esp_xiaozhi_chat_app_t *)arg;
    (void)event_base;
    switch (event_id) {
        case ESP_XIAOZHI_CHAT_EVENT_CONNECTED:
            s_chat_online = true;
            ESP_LOGI(TAG, "connected");
            esp_xiaozhi_chat_display_set_status("Connected");
            esp_xiaozhi_chat_display_set_notification("Connected", 2000);
            esp_xiaozhi_chat_display_set_emotion("happy");
            break;
        case ESP_XIAOZHI_CHAT_EVENT_DISCONNECTED:
            s_chat_online = false;
            ESP_LOGI(TAG, "disconnected");
            esp_xiaozhi_chat_display_set_status("Disconnected");
            esp_xiaozhi_chat_display_set_notification("Disconnected", 2000);
            esp_xiaozhi_chat_display_set_emotion("sad");
            if (xiaozhi_chat_app->data_evt_group) {
                xEventGroupSetBits(xiaozhi_chat_app->data_evt_group, ESP_XIAOZHI_CHAT_APP_OFFLINE);
            }
            break;
        case ESP_XIAOZHI_CHAT_EVENT_AUDIO_CHANNEL_OPENED:
            ESP_LOGI(TAG, "audio channel opened");
            xiaozhi_chat_app->wakeuped = true;
            xiaozhi_chat_app->audio_send_errors = 0;
            esp_xiaozhi_chat_display_set_status("Listening...");
            esp_xiaozhi_chat_display_set_emotion("thinking");
            break;
        case ESP_XIAOZHI_CHAT_EVENT_AUDIO_CHANNEL_CLOSED:
            ESP_LOGI(TAG, "audio channel closed");
            xiaozhi_chat_app->wakeuped = false;
            xiaozhi_chat_app->audio_send_errors = 0;
            esp_xiaozhi_chat_display_set_status("Ready");
            esp_xiaozhi_chat_display_set_emotion("neutral");
            break;
        case ESP_XIAOZHI_CHAT_EVENT_SERVER_GOODBYE:
            ESP_LOGI(TAG, "server goodbye");
            esp_xiaozhi_chat_display_set_status("Goodbye");
            esp_xiaozhi_chat_display_set_notification("Goodbye", 2000);
            esp_xiaozhi_chat_display_set_emotion("neutral");
            if (xiaozhi_chat_app->data_evt_group) {
                xEventGroupSetBits(xiaozhi_chat_app->data_evt_group, ESP_XIAOZHI_CHAT_APP_OFFLINE);
            }
            break;
        default:
            break;
    }
}

static esp_err_t esp_xiaozhi_chat_app_init(esp_xiaozhi_chat_app_t *xiaozhi_chat_app) {
    ESP_RETURN_ON_FALSE(xiaozhi_chat_app != NULL, ESP_ERR_INVALID_ARG, TAG, "Invalid app");

    esp_err_t ret = ESP_OK;
    esp_xiaozhi_chat_info_t info = {0};
    esp_mcp_t *mcp = NULL;
    esp_mcp_property_t *property = NULL;
    esp_mcp_tool_t *tool = NULL;
    xiaozhi_chat_app->chat = 0;

    if (s_camera_upload_lock == NULL) {
        s_camera_upload_lock = xSemaphoreCreateMutex();
        if (s_camera_upload_lock == NULL) {
            ESP_LOGE(TAG, "Failed to create camera upload lock");
            return ESP_ERR_NO_MEM;
        }
    }

    do {
        ret = esp_xiaozhi_chat_get_info(&info);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to get chat info: %s", esp_err_to_name(ret));
            break;
        }

        ret = esp_mcp_create(&mcp);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to create MCP engine: %s", esp_err_to_name(ret));
            break;
        }

        // 开灯
        tool = esp_mcp_tool_create("self.turn_on_light", "打开led灯", turn_on_light_callback);
        esp_mcp_add_tool(mcp, tool);

        // 关灯
        tool = esp_mcp_tool_create("self.turn_off_light", "打开led灯", turn_off_light_callback);
        esp_mcp_add_tool(mcp, tool);

        tool = esp_mcp_tool_create("self.get_device_status",
                                   "Get device status including audio, screen, battery, and network information",
                                   get_device_status_callback);
        esp_mcp_add_tool(mcp, tool);

        tool = esp_mcp_tool_create("self.audio_speaker.set_volume", "Set audio speaker volume (0-100)",
                                   set_volume_callback);
        property = esp_mcp_property_create_with_range("volume", 0, 100);
        esp_mcp_tool_add_property(tool, property);
        esp_mcp_add_tool(mcp, tool);

        tool =
            esp_mcp_tool_create("self.screen.set_brightness", "Set screen brightness (0-100)", set_brightness_callback);
        property = esp_mcp_property_create_with_range("brightness", 0, 100);
        esp_mcp_tool_add_property(tool, property);
        esp_mcp_add_tool(mcp, tool);

        tool = esp_mcp_tool_create("self.screen.set_theme", "Set screen theme (light/dark)", set_theme_callback);
        property = esp_mcp_property_create_with_string("theme", "light");
        esp_mcp_tool_add_property(tool, property);
        esp_mcp_add_tool(mcp, tool);

        tool = esp_mcp_tool_create("self.screen.set_hsv", "Set screen HSV, first value is hue which range is (0, 360), \
                                    second value is saturation which range is (0, 100), \
                                    third value is value which range is (0, 100)",
                                   set_hsv_callback);
        property = esp_mcp_property_create_with_array("HSV", "[120, 80, 50]");
        esp_mcp_tool_add_property(tool, property);
        esp_mcp_add_tool(mcp, tool);

        tool = esp_mcp_tool_create("self.screen.set_rgb", "Set screen RGB, red value range is (0, 255), \
                                    green value range is (0, 255), \
                                    blue value range is (0, 255)",
                                   set_rgb_callback);
        property = esp_mcp_property_create_with_object("RGB", "{\"red\": 0, \"green\": 120, \"blue\": 240}");
        esp_mcp_tool_add_property(tool, property);
        esp_mcp_add_tool(mcp, tool);

        tool = esp_mcp_tool_create_with_context(
            "self.camera.take_photo",
            "Take a photo with an application-managed camera and send it to the vision explain service.",
            camera_take_photo_callback, xiaozhi_chat_app);
        property = esp_mcp_property_create_with_string("question", "What is in this image?");
        esp_mcp_tool_add_property(tool, property);
        property = esp_mcp_property_create_with_string("url", VISION_DEFAULT_URL);
        esp_mcp_tool_add_property(tool, property);
        property = esp_mcp_property_create_with_string("token", VISION_DEFAULT_TOKEN);
        esp_mcp_tool_add_property(tool, property);
        esp_mcp_add_tool(mcp, tool);

        esp_xiaozhi_chat_config_t chat_config = {0};
        chat_config.audio_type = ESP_XIAOZHI_CHAT_AUDIO_TYPE_OPUS;
        chat_config.audio_callback = esp_xiaozhi_chat_app_audio_data;
        chat_config.event_callback = esp_xiaozhi_chat_app_audio_event;
        chat_config.mcp_engine = mcp;
        chat_config.owns_mcp_engine = true;
        chat_config.has_mqtt_config = info.has_mqtt_config;
        chat_config.has_websocket_config = info.has_websocket_config;
#if defined(CONFIG_XIAOZHI_CHAT_APP_TRANSPORT_WEBSOCKET)
        chat_config.has_mqtt_config = false;
#endif
        ret = esp_xiaozhi_chat_init(&chat_config, &xiaozhi_chat_app->chat);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to init chat: %s", esp_err_to_name(ret));
            break;
        }
        s_chat_handle = xiaozhi_chat_app->chat;
        mcp = NULL;

        ret = esp_xiaozhi_chat_start(xiaozhi_chat_app->chat);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to start chat: %s", esp_err_to_name(ret));
            break;
        }
    } while (0);

    if (ret != ESP_OK && xiaozhi_chat_app->chat != 0) {
        esp_xiaozhi_chat_deinit(xiaozhi_chat_app->chat);
        xiaozhi_chat_app->chat = 0;
    }
    if (mcp != NULL) {
        esp_mcp_destroy(mcp);
    }
    esp_xiaozhi_chat_free_info(&info);

    return ret;
}

// 离线命令词动作，顺序与 sdkconfig 里 CONFIG_CN_SPEECH_COMMAND_IDx 一致
typedef enum {
    OFFLINE_CMD_LIGHT_ON = 0,
    OFFLINE_CMD_LIGHT_OFF,
    OFFLINE_CMD_VOLUME_UP,
    OFFLINE_CMD_VOLUME_DOWN,
    OFFLINE_CMD_BRIGHTNESS_UP,
    OFFLINE_CMD_BRIGHTNESS_DOWN,
} offline_cmd_id_t;

/*
 * gmf_afe 事件里的 phrase_id 是“短语在命令表中的全局序号”，不是 CONFIG_CN_SPEECH_COMMAND_IDx。
 * 启动日志会打印对应关系：
 *   Command ID0: phrase 0/1  (打开灯/开灯)
 *   Command ID1: phrase 2/3  (关闭灯/关灯)
 *   Command ID2: phrase 4/5  (增大音量/音量调大)
 *   Command ID3: phrase 6/7  (减小音量/音量调小)
 *   Command ID4: phrase 8/9  (调亮屏幕/屏幕调亮)
 *   Command ID5: phrase 10/11(调暗屏幕/屏幕调暗)
 * 如果以后增删短语，需要同步修改这个映射。
 */
static int offline_phrase_to_cmd(int phrase_id) {
    switch (phrase_id) {
        case 0:
        case 1:
            return OFFLINE_CMD_LIGHT_ON;
        case 2:
        case 3:
            return OFFLINE_CMD_LIGHT_OFF;
        case 4:
        case 5:
            return OFFLINE_CMD_VOLUME_UP;
        case 6:
        case 7:
            return OFFLINE_CMD_VOLUME_DOWN;
        case 8:
        case 9:
            return OFFLINE_CMD_BRIGHTNESS_UP;
        case 10:
        case 11:
            return OFFLINE_CMD_BRIGHTNESS_DOWN;
        default:
            return -1;
    }
}

static void offline_adjust_volume(int delta) {
    apply_volume(current_volume + delta);
    ESP_LOGI(TAG, "[offline] volume: %d", current_volume);
}

static void offline_adjust_brightness(int delta) {
    apply_brightness(current_brightness + delta);
    ESP_LOGI(TAG, "[offline] brightness: %d", current_brightness);
}

static void esp_xiaozhi_chat_app_audio_recorder(void *event, void *ctx) {
    esp_gmf_afe_evt_t *afe_evt = (esp_gmf_afe_evt_t *)event;
    esp_xiaozhi_chat_app_t *xiaozhi_chat_app = (esp_xiaozhi_chat_app_t *)ctx;

    switch (afe_evt->type) {
        case ESP_GMF_AFE_EVT_WAKEUP_START:
            ESP_LOGI(TAG, "wakeup start");
            if (xiaozhi_chat_app->chat != 0 && xiaozhi_chat_app->data_evt_group) {
                xEventGroupSetBits(xiaozhi_chat_app->data_evt_group, ESP_XIAOZHI_CHAT_APP_ONLINE);
            }
            break;
        case ESP_GMF_AFE_EVT_WAKEUP_END:
            ESP_LOGI(TAG, "wakeup end");
            break;
        case ESP_GMF_AFE_EVT_VAD_START:
            ESP_LOGI(TAG, "vad start");
            break;
        case ESP_GMF_AFE_EVT_VAD_END:
            ESP_LOGI(TAG, "vad end");
            break;
        case ESP_GMF_AFE_EVT_VCMD_DECT_TIMEOUT:
            ESP_LOGI(TAG, "vcmd detect timeout");
            break;
        default:
            if (afe_evt->type >= 0 && afe_evt->event_data != NULL) {
                esp_gmf_afe_vcmd_info_t *vcmd_info = (esp_gmf_afe_vcmd_info_t *)afe_evt->event_data;
                int offline_cmd = offline_phrase_to_cmd(vcmd_info->phrase_id);
                ESP_LOGI(TAG, "[offline] phrase_id=%d cmd=%d prob=%d%% str=%s online=%d",
                         vcmd_info->phrase_id, offline_cmd, (int)(vcmd_info->prob * 100), vcmd_info->str,
                         s_chat_online);
                if (s_chat_online) {
                    // 在线时由云端通过 MCP 执行同样的动作，本地不重复执行
                    break;
                }
                switch (offline_cmd) {
                    case OFFLINE_CMD_LIGHT_ON:
                        apply_led_state(true);
                        break;
                    case OFFLINE_CMD_LIGHT_OFF:
                        apply_led_state(false);
                        break;
                    case OFFLINE_CMD_VOLUME_UP:
                        offline_adjust_volume(10);
                        break;
                    case OFFLINE_CMD_VOLUME_DOWN:
                        offline_adjust_volume(-10);
                        break;
                    case OFFLINE_CMD_BRIGHTNESS_UP:
                        offline_adjust_brightness(10);
                        break;
                    case OFFLINE_CMD_BRIGHTNESS_DOWN:
                        offline_adjust_brightness(-10);
                        break;
                    default:
                        break;
                }
            }
            break;
    }
}

static void esp_xiaozhi_chat_app_audio_channel(void *pv) {
    esp_xiaozhi_chat_app_t *xiaozhi_chat_app = (esp_xiaozhi_chat_app_t *)pv;
    const EventBits_t wait_bits = ESP_XIAOZHI_CHAT_APP_ONLINE | ESP_XIAOZHI_CHAT_APP_OFFLINE;
    while (1) {
        EventBits_t bits =
            xEventGroupWaitBits(xiaozhi_chat_app->data_evt_group, wait_bits, pdTRUE, pdFALSE, portMAX_DELAY);
        if (bits & ESP_XIAOZHI_CHAT_APP_ONLINE) {
            if (xiaozhi_chat_app->chat == 0) {
                ESP_LOGW(TAG, "Ignore online event before chat is initialized");
                continue;
            }
            bool audio_opened = false;
            esp_err_t ret =
                esp_xiaozhi_chat_open_audio_channel(xiaozhi_chat_app->chat, &xiaozhi_chat_app->audio, NULL, 0);
            esp_xiaozhi_chat_app_audio_error(ret);
            audio_opened = (ret == ESP_OK);
            if (ret == ESP_OK) {
                ret = esp_xiaozhi_chat_send_wake_word(xiaozhi_chat_app->chat, "你好小智");
                esp_xiaozhi_chat_app_audio_error(ret);
            }
            if (ret == ESP_OK) {
                ret = esp_xiaozhi_chat_send_start_listening(xiaozhi_chat_app->chat, 0);
                esp_xiaozhi_chat_app_audio_error(ret);
            }
            if (ret != ESP_OK && audio_opened) {
                esp_xiaozhi_chat_app_audio_error(esp_xiaozhi_chat_close_audio_channel(xiaozhi_chat_app->chat));
            }
        }

        if (bits & ESP_XIAOZHI_CHAT_APP_OFFLINE) {
            if (xiaozhi_chat_app->chat == 0) {
                ESP_LOGW(TAG, "Ignore offline event before chat is initialized");
                continue;
            }
            xiaozhi_chat_app->wakeuped = false;
            xiaozhi_chat_app->audio_send_errors = 0;
            esp_xiaozhi_chat_app_audio_error(esp_xiaozhi_chat_close_audio_channel(xiaozhi_chat_app->chat));
        }

        xEventGroupClearBits(xiaozhi_chat_app->data_evt_group, wait_bits);
    }
}

static void esp_xiaozhi_chat_app_audio_read(void *pv) {
    int ret = 0;
    int consecutive_errors = 0;
    esp_xiaozhi_chat_app_t *xiaozhi_chat_app = (esp_xiaozhi_chat_app_t *)pv;
    uint8_t *data = esp_gmf_oal_calloc(1, ESP_XIAOZHI_CHAT_REC_READ_SIZE);
    if (data == NULL) {
        ESP_LOGE(TAG, "Failed to allocate memory for audio data");
        vTaskDelete(NULL);
        return;
    }

    while (true) {
        ret = audio_recorder_read_data(data, ESP_XIAOZHI_CHAT_REC_READ_SIZE);
        if (ret > 0) {
            consecutive_errors = 0;
        }

        if (ret > 0 && xiaozhi_chat_app->wakeuped && xiaozhi_chat_app->chat != 0) {
            esp_err_t send_ret = esp_xiaozhi_chat_send_audio_data(xiaozhi_chat_app->chat, (char *)data, ret);
            if (send_ret == ESP_OK) {
                xiaozhi_chat_app->audio_send_errors = 0;
            } else {
                esp_xiaozhi_chat_app_audio_error(send_ret);
                if (send_ret == ESP_FAIL || send_ret == ESP_ERR_TIMEOUT ||
                    send_ret == ESP_ERR_INVALID_STATE) {
                    xiaozhi_chat_app->audio_send_errors++;
                    if (xiaozhi_chat_app->audio_send_errors >= ESP_XIAOZHI_CHAT_APP_AUDIO_SEND_MAX_TRANSIENT_ERRORS) {
                        ESP_LOGW(TAG, "Too many transient audio send failures, closing audio channel");
                        xiaozhi_chat_app->wakeuped = false;
                        xiaozhi_chat_app->audio_send_errors = 0;
                        if (xiaozhi_chat_app->data_evt_group != NULL) {
                            xEventGroupSetBits(xiaozhi_chat_app->data_evt_group, ESP_XIAOZHI_CHAT_APP_OFFLINE);
                        }
                    }
                }
            }
            continue;
        }

        if (ret <= 0) {
            consecutive_errors++;
            if (consecutive_errors == 1 ||
                (consecutive_errors % ESP_XIAOZHI_CHAT_APP_AUDIO_READ_ERROR_LOG_INTERVAL) == 0) {
                ESP_LOGW(TAG, "audio_recorder_read_data failed: %d (consecutive=%d)", ret, consecutive_errors);
            }
            if (consecutive_errors >= ESP_XIAOZHI_CHAT_APP_AUDIO_READ_MAX_ERRORS) {
                ESP_LOGE(TAG, "audio recorder read failed too many times, stopping audio read thread");
                xiaozhi_chat_app->wakeuped = false;
                if (xiaozhi_chat_app->data_evt_group != NULL) {
                    xEventGroupSetBits(xiaozhi_chat_app->data_evt_group, ESP_XIAOZHI_CHAT_APP_OFFLINE);
                }
                esp_xiaozhi_chat_display_set_status("Recorder Error");
                esp_xiaozhi_chat_display_set_notification("Recorder Error", 2000);
                esp_xiaozhi_chat_display_set_emotion("sad");
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(ESP_XIAOZHI_CHAT_APP_AUDIO_READ_ERROR_BACKOFF_MS));
        }
    }

    esp_gmf_oal_free(data);
    xiaozhi_chat_app->read_thread = NULL;
    vTaskDelete(NULL);
}

static esp_err_t esp_xiaozhi_chat_app_audio(esp_xiaozhi_chat_app_t *xiaozhi_chat_app,
                                            esp_board_manager_adapter_info_t bsp_info) {
    ESP_RETURN_ON_FALSE(xiaozhi_chat_app != NULL, ESP_ERR_INVALID_ARG, TAG, "Invalid app");
    ESP_RETURN_ON_FALSE(bsp_info.play_dev != NULL, ESP_ERR_INVALID_ARG, TAG, "Invalid playback device");
    ESP_RETURN_ON_FALSE(bsp_info.rec_dev != NULL, ESP_ERR_INVALID_ARG, TAG, "Invalid record device");

    av_processor_afe_config_t afe_config = DEFAULT_AV_PROCESSOR_AFE_CONFIG();
    afe_config.ai_mode_wakeup = true;
    afe_config.enable_vcmd_detect = true;
    // 关闭 SE(BSS)，减少 CPU0 上 afe_feed 的运算量，避免唤醒后 IDLE0 被饿死。
    afe_config.se_enable = false;
    // 说话时 VAD_START 会重新开启命令检测，所以空闲等待窗口不需要 10s；
    // 缩短可减少唤醒后空闲时 MultiNet+WakeNet 同时运行造成的 CPU 过载和 AFE 丢帧。
    afe_config.vcmd_timeout_ms = 3000;
    afe_config.wakeup_time_ms = 15000;  // 唤醒态保持时间，默认 10s

    audio_manager_config_t config = DEFAULT_AUDIO_MANAGER_CONFIG();
    esp_err_t ret = ESP_OK;
    bool audio_manager_inited = false;
    bool play_dev_opened = false;
    bool rec_dev_opened = false;
    bool playback_opened = false;
    bool recorder_opened = false;
    bool feeder_opened = false;
    bool read_thread_created = false;
    bool audio_channel_created = false;

    config.play_dev = bsp_info.play_dev;
    config.rec_dev = bsp_info.rec_dev;
    s_play_dev = (esp_codec_dev_handle_t)bsp_info.play_dev;
    strcpy(config.mic_layout, bsp_info.mic_layout);
    config.board_sample_rate = bsp_info.sample_rate;
    config.board_bits = bsp_info.sample_bits;
    config.board_channels = bsp_info.channels;
    esp_codec_dev_sample_info_t fs = {
        .sample_rate = config.board_sample_rate,
        .channel = config.board_channels,
        .bits_per_sample = config.board_bits,
    };
    audio_playback_config_t playback_config = DEFAULT_AUDIO_PLAYBACK_CONFIG();
    av_processor_encoder_config_t recorder_cfg = {0};
    audio_recorder_config_t recorder_config = DEFAULT_AUDIO_RECORDER_CONFIG();
    av_processor_decoder_config_t feeder_cfg = {0};
    audio_feeder_config_t feeder_config = DEFAULT_AUDIO_FEEDER_CONFIG();

    do {
        ret = audio_manager_init(&config);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to init audio manager: %s", esp_err_to_name(ret));
            break;
        }
        audio_manager_inited = true;

        if (esp_codec_dev_set_out_vol(config.play_dev, current_volume) != ESP_CODEC_DEV_OK) {
            ret = ESP_FAIL;
            ESP_LOGE(TAG, "Failed to set output volume");
            break;
        }
        if (esp_codec_dev_set_in_gain(config.rec_dev, 26.0) != ESP_CODEC_DEV_OK) {
            ret = ESP_FAIL;
            ESP_LOGE(TAG, "Failed to set input gain");
            break;
        }

        if (esp_codec_dev_open(config.play_dev, &fs) != ESP_CODEC_DEV_OK) {
            ret = ESP_FAIL;
            ESP_LOGE(TAG, "Failed to open playback codec device");
            break;
        }
        play_dev_opened = true;
        if (esp_codec_dev_open(config.rec_dev, &fs) != ESP_CODEC_DEV_OK) {
            ret = ESP_FAIL;
            ESP_LOGE(TAG, "Failed to open record codec device");
            break;
        }
        rec_dev_opened = true;

        ret = audio_playback_open(&playback_config);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to open audio playback: %s", esp_err_to_name(ret));
            break;
        }
        playback_opened = true;

        recorder_cfg.format = AV_PROCESSOR_FORMAT_ID_OPUS;
        recorder_cfg.params.opus.audio_info.sample_rate = xiaozhi_chat_app->audio.sample_rate;
        recorder_cfg.params.opus.audio_info.sample_bits = 16;
        recorder_cfg.params.opus.audio_info.channels = xiaozhi_chat_app->audio.channels;
        recorder_cfg.params.opus.audio_info.frame_duration = xiaozhi_chat_app->audio.frame_duration;
        recorder_cfg.params.opus.enable_vbr = false;
        recorder_cfg.params.opus.bitrate = 24000;

        recorder_config.encoder_cfg = recorder_cfg;
        recorder_config.afe_config = afe_config;
        recorder_config.recorder_event_cb = esp_xiaozhi_chat_app_audio_recorder;
        recorder_config.recorder_ctx = (void *)xiaozhi_chat_app;
        // 离线命令词开启后 MultiNet 检测在 CPU1 的 afe_fetch 中执行，
        // 把 Opus 编解码任务放回 CPU0，避免 CPU1 被编解码和 AI 检测同时占满导致 AFE 缓冲溢出
        recorder_config.recorder_task_config.task_core = 0;
        ret = audio_recorder_open(&recorder_config);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to open audio recorder: %s", esp_err_to_name(ret));
            break;
        }
        recorder_opened = true;

        feeder_cfg.format = AV_PROCESSOR_FORMAT_ID_OPUS;
        feeder_cfg.params.opus.audio_info.sample_rate = xiaozhi_chat_app->audio.sample_rate;
        feeder_cfg.params.opus.audio_info.sample_bits = 16;
        feeder_cfg.params.opus.audio_info.channels = xiaozhi_chat_app->audio.channels;
        feeder_cfg.params.opus.audio_info.frame_duration = xiaozhi_chat_app->audio.frame_duration;

        feeder_config.feeder_task_config.task_core = 0;
        feeder_config.decoder_cfg = feeder_cfg;
        ret = audio_feeder_open(&feeder_config);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to open audio feeder: %s", esp_err_to_name(ret));
            break;
        }
        feeder_opened = true;

        ret = audio_feeder_run();
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to run audio feeder: %s", esp_err_to_name(ret));
            break;
        }

        if (esp_gmf_oal_thread_create(&xiaozhi_chat_app->read_thread, "audio_read", esp_xiaozhi_chat_app_audio_read,
                                      (void *)xiaozhi_chat_app, 3096, 12, true, 1) != ESP_GMF_ERR_OK) {
            ret = ESP_FAIL;
            ESP_LOGE(TAG, "Failed to create audio read thread");
            break;
        }
        read_thread_created = true;

        if (esp_gmf_oal_thread_create(&xiaozhi_chat_app->audio_channel, "audio_channel",
                                      esp_xiaozhi_chat_app_audio_channel, (void *)xiaozhi_chat_app, 3096, 12, true,
                                      1) != ESP_GMF_ERR_OK) {
            ret = ESP_FAIL;
            ESP_LOGE(TAG, "Failed to create audio channel thread");
            break;
        }
        audio_channel_created = true;
    } while (0);

    if (ret != ESP_OK) {
        if (audio_channel_created) {
            esp_gmf_oal_thread_delete(xiaozhi_chat_app->audio_channel);
            xiaozhi_chat_app->audio_channel = NULL;
        }
        if (read_thread_created) {
            esp_gmf_oal_thread_delete(xiaozhi_chat_app->read_thread);
            xiaozhi_chat_app->read_thread = NULL;
        }
        if (feeder_opened) {
            audio_feeder_close();
        }
        if (recorder_opened) {
            audio_recorder_close();
        }
        if (playback_opened) {
            audio_playback_close();
        }
        if (rec_dev_opened) {
            esp_codec_dev_close(config.rec_dev);
        }
        if (play_dev_opened) {
            esp_codec_dev_close(config.play_dev);
        }
        s_play_dev = NULL;
        if (audio_manager_inited) {
            audio_manager_deinit();
        }
    }

    return ret;
}

esp_err_t esp_xiaozhi_chat_app(void) {
    esp_log_level_set("*", ESP_LOG_INFO);
    settings_load();
    if (APP_SETTINGS_ENABLE && s_settings_task == NULL) {
        if (xTaskCreate(settings_writer_task, "settings_save", 4096, NULL, 3, &s_settings_task) != pdPASS) {
            s_settings_task = NULL;
            ESP_LOGE(TAG, "Failed to create settings writer task");
        }
    }

    esp_xiaozhi_chat_app_t *xiaozhi_chat_app = (esp_xiaozhi_chat_app_t *)calloc(1, sizeof(esp_xiaozhi_chat_app_t));
    ESP_RETURN_ON_FALSE(xiaozhi_chat_app, ESP_ERR_NO_MEM, TAG, "Failed to allocate memory for Xiaozhi chat app");
    esp_err_t ret = ESP_OK;
    bool evt_group_created = false;
    bool event_registered = false;
    bool board_inited = false;
    esp_board_manager_adapter_info_t bsp_info = {0};

    do {
        xiaozhi_chat_app->data_evt_group = xEventGroupCreate();
        if (xiaozhi_chat_app->data_evt_group == NULL) {
            ret = ESP_ERR_NO_MEM;
            ESP_LOGE(TAG, "Failed to create event group");
            break;
        }
        evt_group_created = true;

        ret = esp_event_handler_register(ESP_XIAOZHI_CHAT_EVENTS, ESP_EVENT_ANY_ID, esp_xiaozhi_chat_app_event,
                                         xiaozhi_chat_app);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to register chat app event handler: %s", esp_err_to_name(ret));
            break;
        }
        event_registered = true;

        xiaozhi_chat_app->audio = (esp_xiaozhi_chat_audio_t){
            .format = "opus",
            .sample_rate = 16000,
            .channels = 1,
            .frame_duration = 60,
        };

        esp_board_manager_adapter_config_t bsp_config = ESP_BOARD_MANAGER_ADAPTER_CONFIG_DEFAULT();
        bsp_config.enable_lcd = true;
        bsp_config.enable_lcd_backlight = true;
        bsp_config.enable_lvgl = false;
        ret = esp_board_manager_adapter_init(&bsp_config, &bsp_info);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to init board manager adapter: %s", esp_err_to_name(ret));
            break;
        }
        board_inited = true;

        ret = esp_xiaozhi_chat_display_init();
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to init display: %s", esp_err_to_name(ret));
            break;
        }
        // 初始设备状态同步到右侧状态卡片
        esp_xiaozhi_chat_display_set_theme(current_theme);
        esp_xiaozhi_chat_display_set_led_state(current_led_on);
        esp_xiaozhi_chat_display_set_volume(current_volume);
        esp_xiaozhi_chat_display_set_brightness(current_brightness);
        gpio_set_level(10, current_led_on ? 0 : 1); // 恢复 NVS 保存的 LED 状态（低电平点亮）

        ret = esp_xiaozhi_chat_app_init(xiaozhi_chat_app);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to init chat app: %s", esp_err_to_name(ret));
            break;
        }

        ret = esp_xiaozhi_chat_app_audio(xiaozhi_chat_app, bsp_info);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to init chat app audio: %s", esp_err_to_name(ret));
            break;
        }
    } while (0);

    if (ret == ESP_OK) {
        esp_err_t preview_ret = camera_preview_start();
        if (preview_ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to start camera preview: %s", esp_err_to_name(preview_ret));
        }
        return ESP_OK;
    }

    if (xiaozhi_chat_app->chat != 0) {
        esp_xiaozhi_chat_deinit(xiaozhi_chat_app->chat);
        xiaozhi_chat_app->chat = 0;
        s_chat_handle = 0;
    }
    if (event_registered) {
        esp_event_handler_unregister(ESP_XIAOZHI_CHAT_EVENTS, ESP_EVENT_ANY_ID, esp_xiaozhi_chat_app_event);
    }
    if (board_inited) {
        esp_board_manager_adapter_deinit();
    }
    if (evt_group_created) {
        vEventGroupDelete(xiaozhi_chat_app->data_evt_group);
        xiaozhi_chat_app->data_evt_group = NULL;
    }
    free(xiaozhi_chat_app);

    // 即使云端会话初始化失败，也要让摄像头取景器作为主界面启动；语音失败不影响看画面。
    esp_err_t preview_ret = camera_preview_start();
    if (preview_ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start camera preview after init error: %s", esp_err_to_name(preview_ret));
    }
    return ret;
}
