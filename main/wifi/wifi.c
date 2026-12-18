/* WiFi station Example

   This example code is in the Public Domain (or CC0 licensed, at your option.)

   Unless required by applicable law or agreed to in writing, this
   software is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
   CONDITIONS OF ANY KIND, either express or implied.
*/
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_http_server.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "lwip/err.h"
#include "lwip/sys.h"
#include "mqtt_client.h"
#include "wifi/wifi.h"
// #include "protocol_examples_common.h"

/* The examples use WiFi configuration that you can set via project configuration menu

   If you'd rather not, just change the below entries to strings with
   the config you want - ie #define EXAMPLE_WIFI_SSID "mywifissid"
*/
/* 不在源码中提交真实 Wi-Fi 凭据；首次使用请通过网页配网写入 NVS。 */
#define EXAMPLE_ESP_WIFI_SSID ""
#define EXAMPLE_ESP_WIFI_PASS ""
#define EXAMPLE_ESP_MAXIMUM_RETRY 5      //
#define WIFI_CFG_NAMESPACE "wifi_cfg"
#define WIFI_PROV_AP_CHANNEL 1

#if CONFIG_ESP_STATION_EXAMPLE_WPA3_SAE_PWE_HUNT_AND_PECK
#define ESP_WIFI_SAE_MODE WPA3_SAE_PWE_HUNT_AND_PECK
#define EXAMPLE_H2E_IDENTIFIER ""
#elif CONFIG_ESP_STATION_EXAMPLE_WPA3_SAE_PWE_HASH_TO_ELEMENT
#define ESP_WIFI_SAE_MODE WPA3_SAE_PWE_HASH_TO_ELEMENT
#define EXAMPLE_H2E_IDENTIFIER CONFIG_ESP_WIFI_PW_ID
#elif CONFIG_ESP_STATION_EXAMPLE_WPA3_SAE_PWE_BOTH
#define ESP_WIFI_SAE_MODE WPA3_SAE_PWE_BOTH
#define EXAMPLE_H2E_IDENTIFIER CONFIG_ESP_WIFI_PW_ID
#endif
#if CONFIG_ESP_WIFI_AUTH_OPEN
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_OPEN
#elif CONFIG_ESP_WIFI_AUTH_WEP
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WEP
#elif CONFIG_ESP_WIFI_AUTH_WPA_PSK
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WPA_PSK
#elif CONFIG_ESP_WIFI_AUTH_WPA2_PSK
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WPA2_PSK
#elif CONFIG_ESP_WIFI_AUTH_WPA_WPA2_PSK
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WPA_WPA2_PSK
#elif CONFIG_ESP_WIFI_AUTH_WPA3_PSK
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WPA3_PSK
#elif CONFIG_ESP_WIFI_AUTH_WPA2_WPA3_PSK
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WPA2_WPA3_PSK
#elif CONFIG_ESP_WIFI_AUTH_WAPI_PSK
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WAPI_PSK
#endif

/* FreeRTOS event group to signal when we are connected*/
static EventGroupHandle_t s_wifi_event_group;
static volatile bool s_wifi_provisioning_active = false;
static volatile bool s_wifi_connected = false;
static httpd_handle_t s_prov_httpd = NULL;

/* The event group allows multiple bits for each event, but we only care about two events:
 * - we are connected to the AP with an IP
 * - we failed to connect after the maximum amount of retries */
#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT BIT1

static const char *TAG = "wifi station";

static int s_retry_num = 0;

static bool wifi_load_credentials(char *ssid, size_t ssid_size, char *password, size_t password_size)
{
    if (ssid == NULL || password == NULL || ssid_size == 0 || password_size == 0) {
        return false;
    }
    nvs_handle_t handle;
    if (nvs_open(WIFI_CFG_NAMESPACE, NVS_READONLY, &handle) != ESP_OK) {
        return false;
    }
    size_t ssid_len = ssid_size;
    esp_err_t err = nvs_get_str(handle, "ssid", ssid, &ssid_len);
    password[0] = '\0';
    if (err == ESP_OK) {
        size_t pass_len = password_size;
        if (nvs_get_str(handle, "password", password, &pass_len) != ESP_OK) {
            password[0] = '\0';
        }
    }
    nvs_close(handle);
    if (err != ESP_OK) {
        return false;
    }
    ssid[ssid_size - 1] = '\0';
    password[password_size - 1] = '\0';
    if (strcmp(ssid, WIFI_PROV_AP_SSID) == 0) {
        ESP_LOGW(TAG, "Saved Wi-Fi SSID (%s) is the provisioning AP name; ignoring saved credentials", ssid);
        return false;
    }
    return ssid[0] != '\0';
}

static esp_err_t wifi_store_credentials(const char *ssid, const char *password)
{
    if (ssid == NULL || password == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t handle;
    esp_err_t err = nvs_open(WIFI_CFG_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(handle, "ssid", ssid);
    if (err == ESP_OK) {
        if (password[0] != '\0') {
            err = nvs_set_str(handle, "password", password);
        } else {
            err = nvs_erase_key(handle, "password");
            if (err == ESP_ERR_NVS_NOT_FOUND) {
                err = ESP_OK;
            }
        }
    }
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

// wifi的回调函数
static void event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data) {
    if (s_wifi_provisioning_active) {
        return;
    }
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        s_wifi_connected = false;
        if (s_retry_num < EXAMPLE_ESP_MAXIMUM_RETRY) {
            esp_wifi_connect();
            s_retry_num++;
            ESP_LOGI(TAG, "retry to connect to the AP");
        } else {
            xEventGroupSetBits(s_wifi_event_group, WIFI_FAIL_BIT);
        }
        ESP_LOGI(TAG, "connect to the AP fail");
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "got ip:" IPSTR, IP2STR(&event->ip_info.ip));
        s_wifi_connected = true;
        s_retry_num = 0;
        xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

// wifi初始化连接
void wifi_init_sta(void) {
    // 创建事件标志组
    s_wifi_event_group = xEventGroupCreate();

    // 创建一个 LwIP 核心任务，并初始化 LwIP 相关工作。
    ESP_ERROR_CHECK(esp_netif_init());

    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    esp_event_handler_instance_t instance_any_id;
    esp_event_handler_instance_t instance_got_ip;
    ESP_ERROR_CHECK(
        esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL, &instance_any_id));
    ESP_ERROR_CHECK(
        esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &event_handler, NULL, &instance_got_ip));

    char ssid[33] = {0};
    char password[65] = {0};
    bool from_nvs = wifi_load_credentials(ssid, sizeof(ssid), password, sizeof(password));
    if (!from_nvs) {
        strlcpy(ssid, EXAMPLE_ESP_WIFI_SSID, sizeof(ssid));
        strlcpy(password, EXAMPLE_ESP_WIFI_PASS, sizeof(password));
    }
    ESP_LOGI(TAG, "Using %s Wi-Fi credentials for SSID: %s", from_nvs ? "saved" : "built-in", ssid);

    wifi_config_t wifi_config = {0};
    size_t ssid_copy_len = strlen(ssid);
    if (ssid_copy_len > sizeof(wifi_config.sta.ssid)) {
        ssid_copy_len = sizeof(wifi_config.sta.ssid);
    }
    memcpy(wifi_config.sta.ssid, ssid, ssid_copy_len);
    size_t pass_copy_len = strlen(password);
    if (pass_copy_len > sizeof(wifi_config.sta.password)) {
        pass_copy_len = sizeof(wifi_config.sta.password);
    }
    memcpy(wifi_config.sta.password, password, pass_copy_len);

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "wifi_init_sta finished.");

    /* Waiting until either the connection is established (WIFI_CONNECTED_BIT) or connection failed for the maximum
     * number of re-tries (WIFI_FAIL_BIT). The bits are set by event_handler() (see above) */
    EventBits_t bits =
        xEventGroupWaitBits(s_wifi_event_group, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT, pdFALSE, pdFALSE, portMAX_DELAY);

    /* xEventGroupWaitBits() returns the bits before the call returned, hence we can test which event actually
     * happened. */
    if (bits & WIFI_CONNECTED_BIT) {
        ESP_LOGI(TAG, "connected to ap SSID:%s", ssid);
    } else if (bits & WIFI_FAIL_BIT) {
        ESP_LOGI(TAG, "Failed to connect to SSID:%s", ssid);
    } else {
        ESP_LOGE(TAG, "UNEXPECTED EVENT");
    }
}

/*
 * @brief Event handler registered to receive MQTT events
 *
 *  This function is called by the MQTT client event loop.
 *
 * @param handler_args user data registered to the event.
 * @param base Event base for the handler(always MQTT Base in this example).
 * @param event_id The id for the received event.
 * @param event_data The data for the event, esp_mqtt_event_handle_t.
 */
static void mqtt_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data) {
    ESP_LOGD(TAG, "Event dispatched from event loop base=%s, event_id=%" PRIi32 "", base, event_id);
    esp_mqtt_event_handle_t event = event_data;
    esp_mqtt_client_handle_t client = event->client;
    int msg_id;
    switch ((esp_mqtt_event_id_t)event_id) {
        case MQTT_EVENT_CONNECTED: // mqtt连接事件
            ESP_LOGI(TAG, "MQTT_EVENT_CONNECTED");
            // 订阅主题
            msg_id = esp_mqtt_client_subscribe(client, "led002", 0);
            ESP_LOGI(TAG, "sent subscribe successful, msg_id=%d", msg_id);
            break;
        case MQTT_EVENT_DISCONNECTED: // mqtt断开连接事件，打印个日志
            ESP_LOGI(TAG, "MQTT_EVENT_DISCONNECTED");
            break;

        case MQTT_EVENT_SUBSCRIBED: // mqtt已订阅事件
            ESP_LOGI(TAG, "MQTT_EVENT_SUBSCRIBED, msg_id=%d", event->msg_id);
            msg_id = esp_mqtt_client_publish(client, "/topic/qos0", "data", 0, 0, 0);
            ESP_LOGI(TAG, "sent publish successful, msg_id=%d", msg_id);
            break;
        case MQTT_EVENT_UNSUBSCRIBED: // mqtt取消订阅事件
            ESP_LOGI(TAG, "MQTT_EVENT_UNSUBSCRIBED, msg_id=%d", event->msg_id);
            break;
        case MQTT_EVENT_PUBLISHED: // mqtt已发布事件
            ESP_LOGI(TAG, "MQTT_EVENT_PUBLISHED, msg_id=%d", event->msg_id);
            break;
        case MQTT_EVENT_DATA: // mqtt事件数据
            ESP_LOGI(TAG, "MQTT_EVENT_DATA");
            printf("TOPIC=%.*s\r\n", event->topic_len, event->topic);
            printf("DATA=%.*s\r\n", event->data_len, event->data);
            break;
        case MQTT_EVENT_ERROR: // mqtt事件错误
            ESP_LOGI(TAG, "MQTT_EVENT_ERROR");
            break;
        default:
            ESP_LOGI(TAG, "Other event id:%d", event->event_id);
            break;
    }
}

static void log_error_if_nonzero(const char *message, int error_code) {
    if (error_code != 0) {
        ESP_LOGE(TAG, "Last error %s: 0x%x", message, error_code);
    }
}

static void mqtt_app_start(void) {
    esp_mqtt_client_config_t mqtt_cfg = {
        .broker.address.uri = "mqtt://mqtt.bemfa.com:9501",
        .credentials.client_id = "36e8000e0585eeb94e333d8cd359a5db",
    };

    esp_mqtt_client_handle_t client = esp_mqtt_client_init(&mqtt_cfg);
    /* The last argument may be used to pass data to the event handler, in this example mqtt_event_handler */
    esp_mqtt_client_register_event(client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_mqtt_client_start(client);
}

void wifi_connect(void) {
    // Initialize NVS
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // 初始化wifi模块
    ESP_LOGI(TAG, "ESP_WIFI_MODE_STA");
    wifi_init_sta();
}

void wifi_connect_mqtt(void) {
    wifi_connect();
    // mqtt连接
    mqtt_app_start();
}

/* ---------------------------------------------------------------------------
 * SoftAP 网页配网
 * ------------------------------------------------------------------------- */

static const char *s_wifi_prov_index_html =
    "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>小智设备配网</title><style>"
    "body{font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',sans-serif;background:#0f1419;color:#e6edf3;margin:0;padding:24px}"
    ".card{max-width:420px;margin:0 auto;background:#1c232c;padding:24px;border-radius:12px}"
    "h2{margin-top:0;color:#58a6ff}label{display:block;margin-top:16px;color:#c9d1d9}"
    "input{width:100%;box-sizing:border-box;padding:12px;margin-top:6px;background:#0d1117;color:#e6edf3;"
    "border:1px solid #30363d;border-radius:8px;font-size:16px}"
    "button{width:100%;margin-top:22px;padding:13px;background:#1f6feb;color:#fff;border:0;border-radius:8px;font-size:16px}"
    ".hint{margin-top:16px;font-size:13px;color:#8b949e;line-height:1.6}"
    "</style></head><body><div class=\"card\"><h2>小智设备 Wi-Fi 配网</h2>"
    "<form method=\"post\" action=\"/save\">"
    "<label>Wi-Fi 名称（你的手机热点/路由器）</label>"
    "<input name=\"ssid\" maxlength=\"32\" required placeholder=\"例如 MyWiFi\">"
    "<label>Wi-Fi 密码</label><input name=\"password\" type=\"password\" maxlength=\"64\" "
    "placeholder=\"开放网络可留空\">"
    "<button type=\"submit\">保存并连接</button></form>"
    "<div class=\"hint\" style=\"color:#f0b72f\">注意：这里要填手机热点或路由器的名称，不是 XIAOZHI-SETUP。</div>"
    "<div class=\"hint\">保存后设备会自动重启并连接新的 Wi-Fi。</div></div></body></html>";

static const char *s_wifi_prov_success_html =
    "<!DOCTYPE html><html><head><meta charset=\"utf-8\"><title>配网成功</title></head>"
    "<body style=\"font-family:sans-serif;background:#0f1419;color:#e6edf3;text-align:center;padding:48px\">"
    "<h2>保存成功</h2><p>设备正在重启并连接新的 Wi-Fi，请稍候...</p></body></html>";

static int wifi_hex_value(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

static void wifi_url_decode(char *dst, size_t dst_size, const char *src, size_t src_len)
{
    size_t out = 0;
    size_t in = 0;
    while (in < src_len && out + 1 < dst_size) {
        char c = src[in++];
        if (c == '+') {
            c = ' ';
        } else if (c == '%' && in + 1 < src_len) {
            int hi = wifi_hex_value(src[in]);
            int lo = wifi_hex_value(src[in + 1]);
            if (hi >= 0 && lo >= 0) {
                c = (char)((hi << 4) | lo);
                in += 2;
            }
        }
        dst[out++] = c;
    }
    dst[out] = '\0';
}

static bool wifi_form_get_value(const char *body, const char *key, char *out, size_t out_size)
{
    if (body == NULL || key == NULL || out == NULL || out_size == 0) {
        return false;
    }
    const size_t key_len = strlen(key);
    const char *field = body;
    while (field != NULL && *field != '\0') {
        const char *equal = strchr(field, '=');
        if (equal == NULL) {
            return false;
        }
        const char *amp = strchr(equal + 1, '&');
        size_t value_len = amp != NULL ? (size_t)(amp - (equal + 1)) : strlen(equal + 1);
        if ((size_t)(equal - field) == key_len && strncmp(field, key, key_len) == 0) {
            wifi_url_decode(out, out_size, equal + 1, value_len);
            return true;
        }
        field = amp != NULL ? amp + 1 : NULL;
    }
    return false;
}

static esp_err_t wifi_prov_send_error(httpd_req_t *req, const char *status, const char *message)
{
    char page[640];
    snprintf(page, sizeof(page),
             "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
             "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\"></head>"
             "<body style=\"font-family:sans-serif;background:#0f1419;color:#e6edf3;padding:32px\">"
             "<h2>保存失败</h2><p>%s</p>"
             "<p><a style=\"color:#58a6ff\" href=\"/\">返回重新填写</a></p></body></html>",
             message);
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_sendstr(req, page);
}

static esp_err_t wifi_prov_index_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_sendstr(req, s_wifi_prov_index_html);
}

static esp_err_t wifi_prov_save_handler(httpd_req_t *req)
{
    char body[512];
    if (req->content_len <= 0 || req->content_len >= sizeof(body)) {
        return wifi_prov_send_error(req, "400 Bad Request", "表单长度不合法。");
    }

    int received = 0;
    while (received < (int)req->content_len) {
        int ret = httpd_req_recv(req, body + received, req->content_len - received);
        if (ret == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (ret <= 0) {
            return ESP_FAIL;
        }
        received += ret;
    }
    body[received] = '\0';

    char ssid[33] = {0};
    char password[65] = {0};
    if (!wifi_form_get_value(body, "ssid", ssid, sizeof(ssid)) || ssid[0] == '\0') {
        return wifi_prov_send_error(req, "400 Bad Request", "Wi-Fi 名称不能为空。");
    }
    (void)wifi_form_get_value(body, "password", password, sizeof(password));

    const size_t ssid_len = strlen(ssid);
    const size_t password_len = strlen(password);
    if (ssid_len > 32) {
        return wifi_prov_send_error(req, "400 Bad Request", "Wi-Fi 名称最长 32 字节。");
    }
    if (strcmp(ssid, WIFI_PROV_AP_SSID) == 0) {
        return wifi_prov_send_error(
            req, "400 Bad Request",
            "Wi-Fi 名称不能是 XIAOZHI-SETUP，这是设备临时热点名；请填写手机热点或路由器的名称。");
    }
    if (password_len > 0 && (password_len < 8 || password_len > 64)) {
        return wifi_prov_send_error(req, "400 Bad Request", "Wi-Fi 密码需为 8~64 位，开放网络可留空。");
    }

    esp_err_t err = wifi_store_credentials(ssid, password);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to save Wi-Fi credentials: %s", esp_err_to_name(err));
        return wifi_prov_send_error(req, "500 Internal Server Error", "写入 NVS 失败，请重试。");
    }
    ESP_LOGI(TAG, "Saved Wi-Fi credentials for SSID: %s, restarting...", ssid);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    (void)httpd_resp_sendstr(req, s_wifi_prov_success_html);

    // 给浏览器一点时间接收响应，然后重启使新 SSID/密码生效。
    vTaskDelay(pdMS_TO_TICKS(1500));
    esp_restart();
    return ESP_OK;
}

static esp_err_t wifi_start_prov_httpd(void)
{
    if (s_prov_httpd != NULL) {
        return ESP_OK;
    }
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 80;
    config.max_uri_handlers = 4;
    config.stack_size = 4096;
    config.max_open_sockets = 3;
    config.lru_purge_enable = true;

    esp_err_t err = httpd_start(&s_prov_httpd, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start provisioning HTTP server: %s", esp_err_to_name(err));
        return err;
    }

    const httpd_uri_t index_uri = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = wifi_prov_index_handler,
        .user_ctx = NULL,
    };
    const httpd_uri_t save_uri = {
        .uri = "/save",
        .method = HTTP_POST,
        .handler = wifi_prov_save_handler,
        .user_ctx = NULL,
    };
    err = httpd_register_uri_handler(s_prov_httpd, &index_uri);
    if (err == ESP_OK) {
        err = httpd_register_uri_handler(s_prov_httpd, &save_uri);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to register provisioning HTTP handlers: %s", esp_err_to_name(err));
        httpd_stop(s_prov_httpd);
        s_prov_httpd = NULL;
        return err;
    }
    return ESP_OK;
}

esp_err_t wifi_start_provisioning(void)
{
    if (s_wifi_provisioning_active) {
        return ESP_OK;
    }
    s_wifi_provisioning_active = true;
    s_wifi_connected = false;
    ESP_LOGW(TAG, "Starting Wi-Fi provisioning AP: SSID=%s, URL=%s", WIFI_PROV_AP_SSID, WIFI_PROV_AP_URL);

    // 停止 STA，释放 station 数据块；配网期间只用 SoftAP。
    esp_err_t err = esp_wifi_stop();
    if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_STARTED) {
        ESP_LOGW(TAG, "esp_wifi_stop during provisioning: %s", esp_err_to_name(err));
    }

    esp_netif_t *ap_netif = esp_netif_create_default_wifi_ap();
    if (ap_netif == NULL) {
        ESP_LOGE(TAG, "Failed to create AP netif");
        return ESP_FAIL;
    }

    wifi_config_t ap_config = {0};
    strlcpy((char *)ap_config.ap.ssid, WIFI_PROV_AP_SSID, sizeof(ap_config.ap.ssid));
    ap_config.ap.ssid_len = (uint8_t)strlen(WIFI_PROV_AP_SSID);
    strlcpy((char *)ap_config.ap.password, WIFI_PROV_AP_PASSWORD, sizeof(ap_config.ap.password));
    ap_config.ap.channel = WIFI_PROV_AP_CHANNEL;
    ap_config.ap.authmode = WIFI_AUTH_WPA2_PSK;
    ap_config.ap.max_connection = 2;

    err = esp_wifi_set_mode(WIFI_MODE_AP);
    if (err == ESP_OK) {
        err = esp_wifi_set_config(WIFI_IF_AP, &ap_config);
    }
    if (err == ESP_OK) {
        err = esp_wifi_start();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start provisioning AP: %s", esp_err_to_name(err));
        return err;
    }

    esp_netif_ip_info_t ip_info = {0};
    if (esp_netif_get_ip_info(ap_netif, &ip_info) == ESP_OK) {
        ESP_LOGI(TAG, "Provisioning AP IP: " IPSTR, IP2STR(&ip_info.ip));
    }
    return wifi_start_prov_httpd();
}

bool wifi_is_connected(void)
{
    return s_wifi_connected;
}
