#include "camera_preview.h"

#include "esp_camera.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lcd/dvp.h"
#include "esp_xiaozhi_chat_app.h"
#include "esp_xiaozhi_chat_display.h"

#include <stdbool.h>
#include <stdint.h>

#define PREVIEW_TASK_STACK 16384
#define PHOTO_TASK_STACK 16384
#define PREVIEW_TASK_FALLBACK_STACK 10240
#define PREVIEW_TASK_PRIORITY 3
#define PHOTO_TASK_PRIORITY 4
#define PREVIEW_TASK_CORE 1
#define PHOTO_TASK_CORE 1

static const char *TAG = "CAMERA_PREVIEW";

typedef enum {
    PHOTO_STATE_IDLE = 0,
    PHOTO_STATE_BUSY,
    PHOTO_STATE_RESULT,
} photo_state_t;

static bool s_started;
static bool s_photo_worker_ready;
static SemaphoreHandle_t s_state_lock;
static SemaphoreHandle_t s_photo_request;
static volatile photo_state_t s_photo_state = PHOTO_STATE_IDLE;

static photo_state_t photo_state_get(void)
{
    if (s_state_lock == NULL) {
        return s_photo_state;
    }
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    photo_state_t state = s_photo_state;
    xSemaphoreGive(s_state_lock);
    return state;
}

static bool photo_state_try_set(photo_state_t expected, photo_state_t next)
{
    if (s_state_lock == NULL) {
        return false;
    }
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    bool ok = (s_photo_state == expected);
    if (ok) {
        s_photo_state = next;
    }
    xSemaphoreGive(s_state_lock);
    return ok;
}

static void photo_state_force_set(photo_state_t next)
{
    if (s_state_lock == NULL) {
        s_photo_state = next;
        return;
    }
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    s_photo_state = next;
    xSemaphoreGive(s_state_lock);
}

static void photo_worker_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "Photo worker started: stack_free=%u",
             (unsigned)uxTaskGetStackHighWaterMark(NULL));

    for (;;) {
        if (xSemaphoreTake(s_photo_request, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (photo_state_get() != PHOTO_STATE_BUSY) {
            ESP_LOGW(TAG, "Ignoring stale photo request");
            continue;
        }

        ESP_LOGI(TAG, "Photo worker capture start");
        esp_xiaozhi_chat_display_camera_show_message("正在识别", "请稍候...", "");

        char *text = NULL;
        esp_err_t ret = esp_xiaozhi_chat_app_capture_explain_local("请用中文简要描述这张照片的内容。", &text);
        if (ret == ESP_OK && text != NULL && text[0] != '\0') {
            ESP_LOGI(TAG, "Local photo OK: %s", text);
            esp_xiaozhi_chat_display_camera_show_message("识别结果", text,
                                                         "点画面返回；点右侧“拍照”再拍一张");
        } else {
            ESP_LOGE(TAG, "Local photo failed: %s", esp_err_to_name(ret));
            const char *message = "未能获取识别结果，请重试";
            if (ret == ESP_ERR_INVALID_STATE) {
                message = "视觉服务尚未就绪，请先唤醒小智";
            } else if (ret == ESP_ERR_NOT_FOUND) {
                message = "摄像头未取到画面，请重试";
            } else if (ret == ESP_ERR_NOT_FINISHED) {
                message = "视觉识别任务正忙，请稍后重试";
            } else if (ret == ESP_ERR_TIMEOUT) {
                message = "连接视觉服务超时，请重试";
            } else if (ret == ESP_ERR_HTTP_WRITE_DATA || ret == ESP_ERR_HTTP_CONNECT ||
                       ret == ESP_ERR_HTTP_CONNECTING || ret == ESP_ERR_HTTP_FETCH_HEADER ||
                       ret == ESP_ERR_HTTP_CONNECTION_CLOSED || ret == ESP_ERR_HTTP_READ_TIMEOUT ||
                       ret == ESP_ERR_HTTP_INCOMPLETE_DATA || ret == ESP_ERR_HTTP_EAGAIN) {
                message = "上传视觉服务失败，请检查网络后重试";
            } else if (ret == ESP_ERR_NO_MEM) {
                message = "内存不足，无法上传照片";
            } else if (ret == ESP_FAIL) {
                message = "拍照或识别失败，请重试";
            }
            esp_xiaozhi_chat_display_camera_show_message("识别失败", message,
                                                         "点画面返回；点右侧“拍照”重试");
        }
        if (text != NULL) {
            heap_caps_free(text);
        }

        // 覆盖层已经先显示，再把状态切到 RESULT；避免用户在结果还没显示时点击把结果关掉。
        photo_state_force_set(PHOTO_STATE_RESULT);
        ESP_LOGI(TAG, "Photo worker ready: stack_free=%u",
                 (unsigned)uxTaskGetStackHighWaterMark(NULL));
    }
}

static void start_photo_task(void)
{
    ESP_LOGI(TAG, "Photo requested: internal_free=%u psram_free=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));

    if (!s_photo_worker_ready || s_photo_request == NULL ||
        xSemaphoreGive(s_photo_request) != pdTRUE) {
        ESP_LOGE(TAG, "Failed to signal photo worker");
        esp_xiaozhi_chat_display_camera_show_message("拍照失败", "拍照任务不可用", "");
        photo_state_force_set(PHOTO_STATE_RESULT);
    }
}

void camera_preview_camera_tapped(void)
{
    if (!s_started) {
        return;
    }

    photo_state_t state = photo_state_get();
    if (state == PHOTO_STATE_BUSY) {
        return;
    }
    if (state == PHOTO_STATE_RESULT) {
        if (photo_state_try_set(PHOTO_STATE_RESULT, PHOTO_STATE_IDLE)) {
            esp_xiaozhi_chat_display_camera_hide_message();
            ESP_LOGI(TAG, "Return to live preview");
        }
        return;
    }

    if (!photo_state_try_set(PHOTO_STATE_IDLE, PHOTO_STATE_BUSY)) {
        return;
    }
    start_photo_task();
}

void camera_preview_photo_requested(void)
{
    if (!s_started) {
        return;
    }

    photo_state_t state = photo_state_get();
    if (state == PHOTO_STATE_BUSY) {
        return;
    }
    if (state == PHOTO_STATE_RESULT) {
        // 结果页上按“拍照”应直接重拍，不再先要求点一次返回预览。
        if (!photo_state_try_set(PHOTO_STATE_RESULT, PHOTO_STATE_BUSY)) {
            return;
        }
        esp_xiaozhi_chat_display_camera_hide_message();
        ESP_LOGI(TAG, "Retake requested");
        start_photo_task();
        return;
    }

    if (!photo_state_try_set(PHOTO_STATE_IDLE, PHOTO_STATE_BUSY)) {
        return;
    }
    start_photo_task();
}

static void preview_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "Preview task started: stack_free=%u internal_free=%u psram_free=%u",
             (unsigned)uxTaskGetStackHighWaterMark(NULL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));

    int64_t log_time = esp_timer_get_time();
    uint32_t frames = 0;
    bool warned_frame = false;
    bool logged_first_frame = false;

    while (true) {
        if (photo_state_get() != PHOTO_STATE_IDLE) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        camera_fb_t *fb = camera_dvp_fb_get();
        if (fb == NULL) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        if (!logged_first_frame) {
            ESP_LOGI(TAG, "first frame: %dx%d format=%d len=%u",
                     (int)fb->width, (int)fb->height, (int)fb->format, (unsigned)fb->len);
            logged_first_frame = true;
        }

        if (photo_state_get() == PHOTO_STATE_IDLE) {
            if (fb->format == PIXFORMAT_RGB565 && fb->width == 320 && fb->height == 240) {
                esp_xiaozhi_chat_display_update_camera(fb->buf, fb->width, fb->height);
                frames++;
                warned_frame = false;
            } else if (!warned_frame) {
                ESP_LOGW(TAG, "Unexpected camera frame: format=%d %dx%d", (int)fb->format,
                         (int)fb->width, (int)fb->height);
                warned_frame = true;
            }
        }
        camera_dvp_fb_return(fb);

        int64_t now = esp_timer_get_time();
        if (now - log_time >= 5000000LL) {
            ESP_LOGI(TAG, "preview running: %.1f fps, stack_free=%u internal_free=%u",
                     (double)frames * 1000000.0 / (double)(now - log_time),
                     (unsigned)uxTaskGetStackHighWaterMark(NULL),
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
            frames = 0;
            log_time = now;
        }

        vTaskDelay(pdMS_TO_TICKS(5));
    }
}

esp_err_t camera_preview_start(void)
{
    if (s_started) {
        return ESP_OK;
    }

    esp_err_t ret = camera_dvp_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Camera init failed: %s", esp_err_to_name(ret));
        esp_xiaozhi_chat_display_camera_show_message("摄像头不可用", "请检查 GC0308 摄像头连接", "");
        return ret;
    }

    if (s_state_lock == NULL) {
        s_state_lock = xSemaphoreCreateMutex();
        if (s_state_lock == NULL) {
            ESP_LOGE(TAG, "Failed to create photo state lock");
            esp_xiaozhi_chat_display_camera_show_message("摄像头不可用", "初始化拍照状态失败", "");
            return ESP_ERR_NO_MEM;
        }
    }
    if (s_photo_request == NULL) {
        s_photo_request = xSemaphoreCreateBinary();
        if (s_photo_request == NULL) {
            ESP_LOGE(TAG, "Failed to create photo request semaphore");
            esp_xiaozhi_chat_display_camera_show_message("摄像头不可用", "初始化拍照信号量失败", "");
            return ESP_ERR_NO_MEM;
        }
    }

    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(preview_task, "camera_preview", PREVIEW_TASK_STACK, NULL,
                                                    PREVIEW_TASK_PRIORITY, NULL, PREVIEW_TASK_CORE,
                                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ok != pdPASS) {
        ESP_LOGW(TAG, "Failed to create PSRAM-stack preview task, retry internal stack");
        ok = xTaskCreatePinnedToCore(preview_task, "camera_preview", PREVIEW_TASK_FALLBACK_STACK, NULL,
                                     PREVIEW_TASK_PRIORITY, NULL, PREVIEW_TASK_CORE);
    }
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "Failed to create preview task");
        esp_xiaozhi_chat_display_camera_show_message("摄像头不可用", "无法创建预览任务", "");
        return ESP_FAIL;
    }

    s_started = true;
    BaseType_t photo_ok = xTaskCreatePinnedToCoreWithCaps(photo_worker_task, "camera_photo", PHOTO_TASK_STACK, NULL,
                                                          PHOTO_TASK_PRIORITY, NULL, PHOTO_TASK_CORE,
                                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (photo_ok != pdPASS) {
        ESP_LOGE(TAG, "Failed to create persistent photo worker");
        esp_xiaozhi_chat_display_camera_show_message("拍照不可用", "无法创建拍照任务", "");
        return ESP_FAIL;
    }
    s_photo_worker_ready = true;
    ESP_LOGI(TAG, "Camera preview started: internal_free=%u psram_free=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    return ESP_OK;
}
