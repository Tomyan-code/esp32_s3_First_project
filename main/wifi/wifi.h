#ifndef _WIFI_H
#define _WIFI_H

#include "esp_err.h"
#include <stdbool.h>

#define WIFI_PROV_AP_SSID "XIAOZHI-SETUP"
#define WIFI_PROV_AP_PASSWORD "12345678"
#define WIFI_PROV_AP_URL "http://192.168.4.1"

// 连接wifi
void wifi_connect(void);
void wifi_connect_mqtt(void);
bool wifi_is_connected(void);

/**
 * @brief 进入 SoftAP + HTTP 网页配网模式。
 *
 * 设备停止 STA、启动 XIAOZHI-SETUP 热点，在 http://192.168.4.1 提供网页表单；
 * 用户提交新的 SSID/密码后保存到 NVS 并自动重启。
 */
esp_err_t wifi_start_provisioning(void);

#endif
