#include "driver/gpio.h"
#include "esp_board_manager_adapter.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_system.h"
#include "esp_xiaozhi_chat.h"
#include "esp_xiaozhi_chat_app.h"
#include "esp_xiaozhi_chat_display.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "i2s_pcm/audio.h"
#include "lcd/dvp.h"
#include "lcd/lcd.h"
#include "led/led.h"
#include "sdkconfig.h"
#include "wifi/wifi.h"
#include <inttypes.h>
#include <stdio.h>

// xiaozhi 适配层：把本板的 ES8311 / ES7210 / ST7796 句柄交给小智
esp_err_t esp_board_manager_adapter_init(const esp_board_manager_adapter_config_t *config,
                                         esp_board_manager_adapter_info_t *info) {
    if (config == NULL || info == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (play_dev == NULL || rec_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    *info = (esp_board_manager_adapter_info_t){
        .play_dev = play_dev,      // ES8311 播放
        .rec_dev = rec_dev,        // ES7210 录音
        .lcd_panel = panel_handle, // ST7796
        .sample_rate = 16000,
        .sample_bits = 16,
        .channels = 2,
        .mic_layout = "MM",
    };
    return ESP_OK;
}

esp_err_t esp_board_manager_adapter_deinit(void) {
    // 句柄由各模块初始化，适配层只借用，无需释放
    return ESP_OK;
}

esp_err_t esp_board_manager_adapter_set_lcd_backlight(int brightness_percent) {
    lcd_backlight_set(brightness_percent);
    return ESP_OK;
}

void gpio_led_init(void) {
    // 初始化配置
    gpio_config_t io_conf = {};            // 配置结构体初始化为0
    io_conf.intr_type = GPIO_INTR_DISABLE; // 禁用中断
    io_conf.mode = GPIO_MODE_OUTPUT;       // 设置为输出模式
    io_conf.pin_bit_mask = (1ULL << 10);   // 配置引脚10
    io_conf.pull_down_en = 0;              // 禁用下拉
    io_conf.pull_up_en = 0;                // 禁用上拉
    gpio_config(&io_conf);                 // 设置
    gpio_set_level(10, 1);                 // 默认led灯不亮
}

void app_main(void) {

    // lcd屏触摸-显示
    lcd_pca9557_i2c_touch();

    // 提前初始化摄像头：趁内部 RAM 还比较完整时分配内部 DMA 缓冲，
    // 避免 PSRAM DMA 直写导致画面损坏；失败时 camera_preview_start 会再重试。
    esp_err_t camera_ret = camera_dvp_init();
    if (camera_ret != ESP_OK) {
        printf("Camera early init failed: %s\n", esp_err_to_name(camera_ret));
    }

    // 音频接收与输出
    audio_din_dout();

    // wifi连接
    wifi_connect();

    gpio_led_init();
    // 启用小智ai
    esp_err_t app_ret = esp_xiaozhi_chat_app();
    if (app_ret != ESP_OK) {
        printf("Xiaozhi chat app init failed: %s\n", esp_err_to_name(app_ret));
    }
    // 如果设备最终没有拿到 Wi-Fi IP，自动进入配网模式，避免只能依赖触摸按钮恢复。
    if (!wifi_is_connected()) {
        printf("Wi-Fi is not connected, entering provisioning mode\n");
        esp_err_t prov_ret = esp_xiaozhi_chat_app_start_wifi_provisioning();
        if (prov_ret != ESP_OK) {
            printf("Provisioning start failed: %s\n", esp_err_to_name(prov_ret));
        }
    }

    // 摄像头数据采集显示
    // camera_dvp_display();

    // led灯开关控制亮灭
    // led_light();
}
