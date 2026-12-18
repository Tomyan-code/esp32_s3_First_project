#ifndef _DVP_H
#define _DVP_H

#include "esp_camera.h"
#include "esp_err.h"

// 初始化摄像头（JPEG 模式），供小智视觉问答使用；重复调用直接返回 ESP_OK
esp_err_t camera_dvp_init(void);

//摄像头采集数据显示
void camera_dvp_display();

// 线程安全的抓帧/归还接口：预览任务和拍照上传共用摄像头时串行访问驱动。
camera_fb_t *camera_dvp_fb_get(void);
void camera_dvp_fb_return(camera_fb_t *fb);


#endif
