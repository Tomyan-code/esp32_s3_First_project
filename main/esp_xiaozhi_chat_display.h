/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "esp_err.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif  /* __cplusplus */

/**
 * @brief  Initialize display UI using board manager's display
 *
 * @note   This function should be called after esp_board_manager_adapter_init() with enable_lvgl=true
 *
 * @return
 *       - ESP_OK   On success
 *       - ESP_ERR_INVALID_STATE   Board manager display not available
 */
esp_err_t esp_xiaozhi_chat_display_init(void);

/**
 * @brief  Get display width in pixels
 *
 * @param[out] width  Pointer to width in pixels
 *
 * @return
 *       - ESP_OK   On success
 *       - ESP_ERR_INVALID_ARG   If width is NULL
 */
esp_err_t esp_xiaozhi_chat_display_get_width(int *width);

/**
 * @brief  Get display height in pixels
 *
 * @param[out] height  Pointer to height in pixels
 *
 * @return
 *       - ESP_OK   On success
 *       - ESP_ERR_INVALID_ARG   If height is NULL
 */
esp_err_t esp_xiaozhi_chat_display_get_height(int *height);

/**
 * @brief  Update LCD status text
 *
 * @param[in] status  Status text to display
 *
 * @return
 *       - ESP_OK   On success
 *       - ESP_ERR_INVALID_STATE   If display not initialized
 */
esp_err_t esp_xiaozhi_chat_display_set_status(const char *status);

/**
 * @brief  Update LCD subtitle text (same as status in current UI)
 *
 * @param[in] subtitle  Subtitle text to display
 *
 * @return
 *       - ESP_OK   On success
 *       - ESP_ERR_INVALID_STATE   If display not initialized
 */
esp_err_t esp_xiaozhi_chat_display_set_subtitle(const char *subtitle);

/**
 * @brief  Update LCD volume display / backlight
 *
 * @param[in] volume  Volume value (0-100), used for backlight when supported
 *
 * @return
 *       - ESP_OK   On success
 *       - ESP_ERR_INVALID_STATE   If display not initialized
 */
esp_err_t esp_xiaozhi_chat_display_set_volume(int volume);

/**
 * @brief  Update LCD backlight brightness
 *
 * @param[in] brightness  Brightness value (0-100)
 *
 * @return
 *       - ESP_OK   On success
 *       - ESP_ERR_INVALID_STATE   If display not initialized
 */
esp_err_t esp_xiaozhi_chat_display_set_brightness(int brightness);

/**
 * @brief  Show notification on display
 *
 * @param[in] notification   Notification text to display
 * @param[in] duration_ms    Duration in milliseconds (default: 3000)
 *
 * @return
 *       - ESP_OK   On success
 *       - ESP_ERR_INVALID_STATE   If display not initialized
 */
esp_err_t esp_xiaozhi_chat_display_set_notification(const char *notification, int duration_ms);

/**
 * @brief  Set emotion icon on display
 *
 * @param[in] emotion  Emotion name (e.g., "happy", "sad", "neutral")
 *
 * @return
 *       - ESP_OK   On success
 *       - ESP_ERR_INVALID_STATE   If display not initialized
 */
esp_err_t esp_xiaozhi_chat_display_set_emotion(const char *emotion);

/**
 * @brief  Set chat message on display
 *
 * @param[in] role     Message role: "user", "assistant", or "system"
 * @param[in] content  Message content
 *
 * @return
 *       - ESP_OK   On success
 *       - ESP_ERR_INVALID_STATE   If display not initialized
 */
esp_err_t esp_xiaozhi_chat_display_set_chat_message(const char *role, const char *content);

/**
 * @brief  Set icon on display
 *
 * @param[in] icon  Icon text or symbol
 *
 * @return
 *       - ESP_OK   On success
 *       - ESP_ERR_INVALID_STATE   If display not initialized
 */
esp_err_t esp_xiaozhi_chat_display_set_icon(const char *icon);

/**
 * @brief  Set image (preview image or other image) on display
 *
 * @param[in] image  Pointer to LVGL image descriptor (lv_img_dsc_t* or lv_image_dsc_t*, can be NULL to hide)
 *
 * @return
 *       - ESP_OK   On success
 *       - ESP_ERR_INVALID_STATE   If display not initialized
 */
esp_err_t esp_xiaozhi_chat_display_set_image(const void *image);

/**
 * @brief  Set display theme
 *
 * @param[in] theme_name  Theme name: "light" or "dark"
 *
 * @return
 *       - ESP_OK   On success
 *       - ESP_ERR_INVALID_STATE   If display not initialized
 */
esp_err_t esp_xiaozhi_chat_display_set_theme(const char *theme_name);

/**
 * @brief  更新左侧摄像头取景框中的一帧图像
 *
 * 帧数据为 GC0308 输出的 RGB565（高字节在前）。显示层会做字节序转换和镜像，
 * 并把 320x240 图像放进取景区域。
 */
esp_err_t esp_xiaozhi_chat_display_update_camera(const uint8_t *frame, int width, int height);

/**
 * @brief  在摄像头取景框内显示“正在识别/识别结果”覆盖层
 *
 * 覆盖层只占据左侧摄像头区域，顶部状态栏、右侧状态/按钮区和底部提示栏保持不变。
 */
esp_err_t esp_xiaozhi_chat_display_camera_show_message(const char *title, const char *text, const char *hint);

/**
 * @brief  隐藏摄像头取景框内的文字覆盖层，恢复实时预览
 */
esp_err_t esp_xiaozhi_chat_display_camera_hide_message(void);

/**
 * @brief  更新右侧状态卡片的 LED 状态
 */
esp_err_t esp_xiaozhi_chat_display_set_led_state(bool on);

#ifdef __cplusplus
}
#endif  /* __cplusplus */
