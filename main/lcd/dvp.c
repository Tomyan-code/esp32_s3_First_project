#include "dvp.h"
#include "esp_lcd_panel_ops.h"
#include "lcd.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <stdbool.h>
#include <stdio.h>

static const char *TAG = "CAMERA";
static SemaphoreHandle_t s_camera_fb_lock = NULL;
static bool camera_inited = false;

#define CAM_PIN_PWDN -1  // power down is not used
#define CAM_PIN_RESET -1 // software reset will be performed
#define CAM_PIN_XCLK 5
#define CAM_PIN_SIOD -1
#define CAM_PIN_SIOC -1

#define CAM_PIN_D7 9
#define CAM_PIN_D6 4
#define CAM_PIN_D5 6
#define CAM_PIN_D4 15
#define CAM_PIN_D3 17
#define CAM_PIN_D2 8
#define CAM_PIN_D1 18
#define CAM_PIN_D0 16
#define CAM_PIN_VSYNC 3
#define CAM_PIN_HREF 46
#define CAM_PIN_PCLK 7

static camera_config_t camera_config = {
    .pin_pwdn = CAM_PIN_PWDN,
    .pin_reset = CAM_PIN_RESET,
    .pin_xclk = CAM_PIN_XCLK,
    .pin_sccb_sda = CAM_PIN_SIOD,
    .pin_sccb_scl = CAM_PIN_SIOC,

    .pin_d7 = CAM_PIN_D7,
    .pin_d6 = CAM_PIN_D6,
    .pin_d5 = CAM_PIN_D5,
    .pin_d4 = CAM_PIN_D4,
    .pin_d3 = CAM_PIN_D3,
    .pin_d2 = CAM_PIN_D2,
    .pin_d1 = CAM_PIN_D1,
    .pin_d0 = CAM_PIN_D0,
    .pin_vsync = CAM_PIN_VSYNC,
    .pin_href = CAM_PIN_HREF,
    .pin_pclk = CAM_PIN_PCLK,

    // XCLK 20MHz or 10MHz for OV2640 double FPS (Experimental)
    .xclk_freq_hz = 20000000,
    .ledc_timer = LEDC_TIMER_0,
    .ledc_channel = LEDC_CHANNEL_0,

    .pixel_format = PIXFORMAT_RGB565, // YUV422,GRAYSCALE,RGB565,JPEG
    .frame_size =
        FRAMESIZE_QVGA, // QQVGA-UXGA, For ESP32, do not use sizes above QVGA when not JPEG. The performance of the
                        // ESP32-S series has improved a lot, but JPEG mode always gives better frame rates.

    .jpeg_quality = 12, // 0-63, for OV series camera sensors, lower number means higher quality
    .fb_count = 1,      // When jpeg mode is used, if fb_count more than one, the driver will work in continuous mode.
    .fb_location = CAMERA_FB_IN_PSRAM,
    .grab_mode = CAMERA_GRAB_WHEN_EMPTY,
    .jpeg_buffer_size = 0, // Set to a custom size in bytes for JPEG mode, or 0 to use the default size
    .sccb_i2c_port = I2C_NUM_0};

static camera_config_t camera_explain_config = {
    .pin_pwdn = CAM_PIN_PWDN,
    .pin_reset = CAM_PIN_RESET,
    .pin_xclk = CAM_PIN_XCLK,
    .pin_sccb_sda = CAM_PIN_SIOD, // -1：复用已初始化的 I2C0（PCA9557/FT6x36 所在总线）
    .pin_sccb_scl = CAM_PIN_SIOC,

    .pin_d7 = CAM_PIN_D7,
    .pin_d6 = CAM_PIN_D6,
    .pin_d5 = CAM_PIN_D5,
    .pin_d4 = CAM_PIN_D4,
    .pin_d3 = CAM_PIN_D3,
    .pin_d2 = CAM_PIN_D2,
    .pin_d1 = CAM_PIN_D1,
    .pin_d0 = CAM_PIN_D0,
    .pin_vsync = CAM_PIN_VSYNC,
    .pin_href = CAM_PIN_HREF,
    .pin_pclk = CAM_PIN_PCLK,

    .xclk_freq_hz = 20000000,
    .ledc_timer = LEDC_TIMER_0,   // LCD 背光用的是 timer2/channel2，不冲突
    .ledc_channel = LEDC_CHANNEL_0,

    .pixel_format = PIXFORMAT_RGB565, // GC0308 不支持硬件 JPEG，取 RGB565 后在设备端软件编码 JPEG
    .frame_size = FRAMESIZE_QVGA,
    .jpeg_quality = 12,
    // 双缓冲 + WHEN_EMPTY：预览任务等待 LVGL 绘制时仍会占用一帧，
    // 拍照任务需要另一帧，单缓冲会导致拍照一直取不到帧而超时。
    .fb_count = 2,
    .fb_location = CAMERA_FB_IN_PSRAM,
    .grab_mode = CAMERA_GRAB_WHEN_EMPTY,
    .jpeg_buffer_size = 0,
    .sccb_i2c_port = I2C_NUM_0};

// 初始化摄像头
static esp_err_t init_camera(void) {

    // 配置PWEN掉电控制引脚为输出模式
    pca9557_set_mode(dev_handle, PCA9557_IO2, OUTPUT_MODE);
    // 启用正常模式 PWEN = 0
    pca9557_set_level(dev_handle, PCA9557_IO2, LOW_LEVEL);

    // 初始化摄像头
    esp_err_t err = esp_camera_init(&camera_config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Camera Init Failed");
        return err;
    }

    return ESP_OK;
}

esp_err_t camera_dvp_init(void) {
    if (camera_inited) {
        return ESP_OK;
    }

    // 摄像头电源控制：PCA9557 IO2，低电平为正常工作模式
    esp_err_t err = pca9557_set_mode(dev_handle, PCA9557_IO2, OUTPUT_MODE);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to set camera power pin mode: %s", esp_err_to_name(err));
        return err;
    }
    err = pca9557_set_level(dev_handle, PCA9557_IO2, LOW_LEVEL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to power on camera: %s", esp_err_to_name(err));
        return err;
    }

    /*
     * ESP32-S3 上摄像头直接写 PSRAM（PSRAM DMA）存在已知的丢字节/图像损坏问题。
     * 优先使用内部 DMA 缓冲，接收完一帧再拷贝到 PSRAM 帧缓冲。
     * 此时 s_state 尚未创建，setter 会返回 INVALID_STATE，但模式已经在驱动里生效。
     */
    bool internal_dma = false;
#if defined(CONFIG_CAMERA_PSRAM_DMA)
    (void)esp_camera_set_psram_mode(false);
#endif
    err = esp_camera_init(&camera_explain_config);
    if (err == ESP_OK) {
        internal_dma = true;
    } else {
        ESP_LOGW(TAG, "Camera internal DMA init failed (%s), retry with PSRAM DMA",
                 esp_err_to_name(err));
#if defined(CONFIG_CAMERA_PSRAM_DMA)
        (void)esp_camera_set_psram_mode(true);
#endif
        err = esp_camera_init(&camera_explain_config);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Camera Init Failed: %s", esp_err_to_name(err));
        return err;
    }

    camera_inited = true;
    if (s_camera_fb_lock == NULL) {
        s_camera_fb_lock = xSemaphoreCreateMutex();
    }
    ESP_LOGI(TAG, "Camera init success (RGB565, QVGA), DMA mode: %s",
             internal_dma ? "internal" : "PSRAM");
    return ESP_OK;
}

camera_fb_t *camera_dvp_fb_get(void)
{
    if (!camera_inited) {
        return NULL;
    }
    if (s_camera_fb_lock != NULL) {
        xSemaphoreTake(s_camera_fb_lock, portMAX_DELAY);
    }
    camera_fb_t *fb = esp_camera_fb_get();
    if (s_camera_fb_lock != NULL) {
        xSemaphoreGive(s_camera_fb_lock);
    }
    return fb;
}

void camera_dvp_fb_return(camera_fb_t *fb)
{
    if (fb == NULL) {
        return;
    }
    if (s_camera_fb_lock != NULL) {
        xSemaphoreTake(s_camera_fb_lock, portMAX_DELAY);
    }
    esp_camera_fb_return(fb);
    if (s_camera_fb_lock != NULL) {
        xSemaphoreGive(s_camera_fb_lock);
    }
}

// 摄像头采集数据展示
void camera_dvp_display() {
    // 摄像头初始化
    ESP_ERROR_CHECK(init_camera());
    // 摄像头镜像
    sensor_t *s = esp_camera_sensor_get();
    s->set_hmirror(s, 1);

    while (1) {
        // 获取采集的图片信息
        ESP_LOGI(TAG, "Taking picture...");
        camera_fb_t *pic = esp_camera_fb_get();

        // 输出采集的图像的大小
        ESP_LOGI(TAG, "Picture taken! Its size was: %zu bytes", pic->len);

        // 把采集的图片显示在lcd屏幕
        esp_lcd_panel_draw_bitmap(panel_handle, 0, 0, pic->width, pic->height, pic->buf);

        // 把摄像头缓冲区归还
        esp_camera_fb_return(pic);
    }
}
