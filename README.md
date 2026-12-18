# ESP32-S3 小智桌面终端

基于 ESP-IDF v5.5.5 和 `espressif__esp_xiaozhi` 组件的 ESP32-S3 综合项目。

仓库不包含真实 Wi-Fi 凭据。首次使用时请通过网页配网填写要连接的路由器或手机热点。

## 硬件

- ESP32-S3-WROOM-1-N16R8，16MB Flash，8MB Octal PSRAM
- ST7796 480x320 LCD，FT6x36 电容触摸
- GC0308 摄像头（软件 JPEG）
- ES8311 播放 + ES7210 双麦克风
- PCA9557 I/O 扩展器
- TF 卡槽：当前未实现、未使用（没有插卡）

## 当前功能

- 离线唤醒词“你好小智” + 云端语音对话
- 离线命令词：开关灯、音量加减、亮度调节
- MCP 工具：灯光、音量、亮度、主题、状态查询、摄像头拍照
- LVGL 仪表盘：摄像头预览、右侧控制卡片、深色/浅色主题
- 触摸拍照、本地 JPEG 编码、云端视觉识别
- 语音触发云端摄像头工具，返回识别文本
- 网页配网：临时热点 `XIAOZHI-SETUP`，地址 `http://192.168.4.1`
- NVS 保存音量/亮度/主题/LED/HSV/RGB
- Wi-Fi 连接失败后自动回到配网模式

## 配网流程

1. 点击顶栏“配网”；
2. 手机/电脑连接临时热点：
   - SSID：`XIAOZHI-SETUP`
   - 密码：`12345678`
3. 浏览器访问 `http://192.168.4.1`；
4. 填写要连接的 2.4GHz Wi-Fi 名称和密码（不能填写 `XIAOZHI-SETUP`）；
5. 保存后设备重启并连接目标 Wi-Fi。

如果连接失败，设备会在重试后自动重新开启 `XIAOZHI-SETUP` 进入配网模式。

## 构建

环境：

- ESP-IDF v5.5.5
- 目标：`esp32s3`

修改 `sdkconfig` 后需要重新配置：

```powershell
idf.py reconfigure
```

首次从仓库克隆后，`managed_components` 不会随仓库提交，需要先让组件管理器下载依赖，再应用本项目的组件补丁：

```powershell
idf.py reconfigure
powershell -ExecutionPolicy Bypass -File .\apply_patches.ps1
idf.py build
```

补丁源文件位于 `patches/managed_components/`。如果依赖组件已经存在于 `managed_components/`，也可以直接运行 `apply_patches.ps1`。

如果完整构建遇到 `esp-dsp` 的 GCC 14.2 ICE，项目已在
`managed_components/espressif__esp-dsp/modules/conv/float/dspi_conv_f32_ansi.c`
加入 `#pragma GCC optimize("O0")` 规避。建议在 `build` 目录使用：

```powershell
ninja -j2
```

当前 App 分区空间比较紧张，约剩余 3%（约 190KB），后续加功能前需要考虑裁剪或调整分区表。

## 关键参数与限制

- **浅色主题亮度保护**：`LIGHT_THEME_MAX_BRIGHTNESS = 30`。实测浅色主题 + 高亮度会因整机供电余量不足导致 FT6x36 I2C 失败，因此浅色主题下限制亮度；深色主题可使用更高亮度。若需要浅色高亮度，需要改善供电。
- **AFE SE/BSS 关闭**：`afe_config.se_enable = false`。唤醒后 Opus 编解码和 AFE 处理会让 CPU0 过载并触发 `task_wdt`；关闭 SE/BSS 后看门狗问题解决，代价是失去双麦语音增强，改用单麦。若恢复 SE，需要重新平衡 Opus 与 AFE 的 CPU 分配并重新测试。
- **HTTPS 视觉请求使用软件 AES**：`CONFIG_MBEDTLS_HARDWARE_AES` 已关闭。硬件 AES 对 PSRAM 中 TLS 数据需要额外的内部 DMA 临时缓冲，拍照时内存不足会失败；CPU 240MHz 下软件 AES 满足当前需求。
- **TF 卡**：未实现 SDMMC/FATFS 挂载，也没有插卡。
- **OTA**：分区表有 OTA 分区，但主程序没有 OTA 升级逻辑。
- **配网启动异常**：如果 SoftAP/HTTP Server 启动本身失败，当前需要重启设备后再次尝试配网。
- 开机日志中的 `ESP_XIAOZHI_KEYSTORE: Failed to open NVS handle: ESP_ERR_NVS_NOT_FOUND` 目前不影响功能，后续可确认是否需要初始化。

## 当前稳定版本

```text
Build marker: camera/touch FreeRTOS r22 public-repo-clean 2026-12-18
```

本地备份目录不提交到 Git 仓库。

## 已修改的托管组件

- `espressif__esp_xiaozhi/src/esp_xiaozhi_board.c`：板卡信息缓存
- `espressif__esp_xiaozhi/src/esp_xiaozhi_vision.c`：视觉请求 HTTPS 优先、IPv4、超时、回退和 URL 日志
- `espressif__esp_lvgl_port/src/lvgl9/esp_lvgl_port_touch.c`：触摸读取重试、调试日志开关
- `espressif__esp-dsp/modules/conv/float/dspi_conv_f32_ansi.c`：GCC 14.2 编译 ICE 规避
- `jason-mao__av_processor/include/audio_processor.h`、`src/audio_processor.c`：增加并透传 `se_enable`，用于关闭 AFE SE/BSS

托管组件补丁文件位于 `patches/managed_components/`，使用 `apply_patches.ps1` 应用。
