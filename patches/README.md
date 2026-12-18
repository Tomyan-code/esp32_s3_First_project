# Managed Component Patches

这些文件是从 `managed_components/` 中复制出来的本地修改，仓库不提交整个
`managed_components/` 目录，因此需要在依赖下载后重新应用。

使用方式：

```powershell
idf.py reconfigure
powershell -ExecutionPolicy Bypass -File .\apply_patches.ps1
```

补丁列表：

- `espressif__esp_xiaozhi/src/esp_xiaozhi_board.c`：板卡信息缓存；
- `espressif__esp_xiaozhi/src/esp_xiaozhi_vision.c`：视觉请求 HTTPS 优先、IPv4、回退和超时处理；
- `espressif__esp_lvgl_port/src/lvgl9/esp_lvgl_port_touch.c`：触摸读取重试和调试日志开关；
- `espressif__esp-dsp/modules/conv/float/dspi_conv_f32_ansi.c`：GCC 14.2 编译 ICE 规避；
- `jason-mao__av_processor/include/audio_processor.h`、`src/audio_processor.c`：AFE SE/BSS 开关。
