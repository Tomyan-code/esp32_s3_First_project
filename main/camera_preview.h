#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 启动摄像头实时取景（把画面更新到主界面左侧 320x240 取景框）。
 */
esp_err_t camera_preview_start(void);

/**
 * @brief 用户点击了取景框或右侧“拍照”按钮。
 *
 * 空闲时开始拍照/识别；显示识别结果时再次点击则返回实时预览；识别中忽略点击。
 */
void camera_preview_camera_tapped(void);

/**
 * @brief 用户点击了右侧“拍照”按钮。
 *
 * 空闲时开始拍照；显示识别结果时直接隐藏结果并重新拍一张；识别中忽略。
 * 与点击取景框的区别是：取景框在结果状态下点击返回实时预览。
 */
void camera_preview_photo_requested(void);

#ifdef __cplusplus
}
#endif
