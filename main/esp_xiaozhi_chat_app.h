/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "sdkconfig.h"
#include "esp_err.h"
#include "esp_event.h"
#include "esp_xiaozhi_chat.h"
#include "esp_gmf_oal_thread.h"

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

#define ESP_XIAOZHI_CHAT_REC_READ_SIZE CONFIG_XIAOZHI_UDP_MAX_AUDIO_PAYLOAD_SIZE
#define ESP_XIAOZHI_CHAT_APP_ONLINE (1 << 1)
#define ESP_XIAOZHI_CHAT_APP_OFFLINE (1 << 2)

/**
 * @brief  ESP IoT Chat App structure
 *
 * @note   This structure is used to store the Xiaozhi chat app data
 */
typedef struct esp_xiaozhi_chat_app_s {
    bool                       wakeuped;       /*!< Wake-up state flag */
    int                        audio_send_errors; /*!< Consecutive transient audio send failures */
    EventGroupHandle_t         data_evt_group;  /*!< Data event group */
    esp_xiaozhi_chat_handle_t  chat;           /*!< Xiaozhi chat handle */
    esp_xiaozhi_chat_audio_t   audio;          /*!< Audio configuration */
    esp_gmf_oal_thread_t       read_thread;    /*!< Audio data read thread */
    esp_gmf_oal_thread_t       audio_channel;  /*!< Audio channel thread */
} esp_xiaozhi_chat_app_t;

/**
 * @brief  Run the Xiaozhi chat application
 *
 * @return
 *       - ESP_OK   On success
 *       - ESP_ERR_NO_MEM   Failed to allocate app context
 */
esp_err_t esp_xiaozhi_chat_app(void);

/**
 * @brief  触摸拍照：用当前聊天保存的视觉端点抓图并调用视觉解释服务
 *
 * 与云端 MCP 的 self.camera.take_photo 共用同一套摄像头/JPEG/上传代码。
 * 成功后 *out_text 为堆上字符串，调用方用 heap_caps_free() 释放。
 */
esp_err_t esp_xiaozhi_chat_app_capture_explain_local(const char *question, char **out_text);

// 右侧触摸按钮动作，与云端 MCP / 离线命令共用同一套设备状态。
void esp_xiaozhi_chat_app_toggle_led(void);
void esp_xiaozhi_chat_app_adjust_volume(int delta);
void esp_xiaozhi_chat_app_adjust_brightness(int delta);
void esp_xiaozhi_chat_app_toggle_theme(void);
esp_err_t esp_xiaozhi_chat_app_start_wifi_provisioning(void);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
