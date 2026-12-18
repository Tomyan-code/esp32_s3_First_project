#ifndef _AUDIO_h
#define _AUDIO_H

#include "esp_codec_dev.h"

// 供 xiaozhi 适配层使用的全局句柄
extern esp_codec_dev_handle_t play_dev;
extern esp_codec_dev_handle_t rec_dev;

//音频接收与输出
void audio_din_dout();


#endif
