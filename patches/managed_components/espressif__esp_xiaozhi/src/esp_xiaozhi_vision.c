/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <esp_check.h>
#include <esp_crt_bundle.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_xiaozhi_board.h"
#include "esp_xiaozhi_vision.h"

#define ESP_XIAOZHI_VISION_BOUNDARY "----ESP32_CAMERA_BOUNDARY"

typedef struct {
    char *buf;
    size_t size;
    size_t len;
} esp_xiaozhi_vision_response_t;

static esp_err_t esp_xiaozhi_vision_http_event_handler(esp_http_client_event_t *event)
{
    esp_xiaozhi_vision_response_t *ctx = (esp_xiaozhi_vision_response_t *)event->user_data;
    if (ctx == NULL || ctx->buf == NULL || ctx->size == 0 || event->event_id != HTTP_EVENT_ON_DATA) {
        return ESP_OK;
    }

    size_t copy_len = event->data_len;
    if (ctx->len + copy_len >= ctx->size) {
        copy_len = ctx->size - ctx->len - 1;
    }
    if (copy_len > 0) {
        memcpy(ctx->buf + ctx->len, event->data, copy_len);
        ctx->len += copy_len;
        ctx->buf[ctx->len] = '\0';
    }

    return ESP_OK;
}

static bool esp_xiaozhi_vision_http_retryable(esp_err_t err)
{
    return err == ESP_ERR_HTTP_CONNECT ||
           err == ESP_ERR_HTTP_WRITE_DATA ||
           err == ESP_ERR_HTTP_FETCH_HEADER ||
           err == ESP_ERR_HTTP_CONNECTING ||
           err == ESP_ERR_HTTP_EAGAIN ||
           err == ESP_ERR_HTTP_CONNECTION_CLOSED ||
           err == ESP_ERR_HTTP_READ_TIMEOUT ||
           err == ESP_ERR_HTTP_INCOMPLETE_DATA ||
           err == ESP_ERR_TIMEOUT;
}

esp_err_t esp_xiaozhi_vision_init(esp_xiaozhi_vision_t *vision,
                                  const char *url,
                                  const char *token)
{
    ESP_RETURN_ON_FALSE(vision != NULL, ESP_ERR_INVALID_ARG, "ESP_XIAOZHI_VISION", "Invalid vision");

    memset(vision, 0, sizeof(*vision));
    return esp_xiaozhi_vision_set_endpoint(vision, url, token);
}

esp_err_t esp_xiaozhi_vision_set_endpoint(esp_xiaozhi_vision_t *vision,
                                          const char *url,
                                          const char *token)
{
    ESP_RETURN_ON_FALSE(vision != NULL, ESP_ERR_INVALID_ARG, "ESP_XIAOZHI_VISION", "Invalid vision");
    ESP_RETURN_ON_FALSE(url == NULL || strlen(url) < sizeof(vision->explain_url), ESP_ERR_INVALID_SIZE,
                        "ESP_XIAOZHI_VISION", "Set endpoint failed: URL is too long");
    ESP_RETURN_ON_FALSE(token == NULL || strlen(token) < sizeof(vision->explain_token), ESP_ERR_INVALID_SIZE,
                        "ESP_XIAOZHI_VISION", "Set endpoint failed: token is too long");

    if (url != NULL) {
        strlcpy(vision->explain_url, url, sizeof(vision->explain_url));
    } else {
        vision->explain_url[0] = '\0';
    }

    if (token != NULL) {
        strlcpy(vision->explain_token, token, sizeof(vision->explain_token));
    } else {
        vision->explain_token[0] = '\0';
    }

    return ESP_OK;
}

esp_err_t esp_xiaozhi_vision_explain_jpeg(const esp_xiaozhi_vision_t *vision,
                                          const char *log_tag,
                                          const char *filename,
                                          const char *question,
                                          const uint8_t *jpeg_data,
                                          size_t jpeg_len,
                                          char *out_buf,
                                          size_t buf_size,
                                          size_t *out_len)
{
    ESP_RETURN_ON_FALSE(vision != NULL, ESP_ERR_INVALID_ARG, log_tag, "Invalid vision");
    ESP_RETURN_ON_FALSE(filename != NULL, ESP_ERR_INVALID_ARG, log_tag, "Invalid filename");
    ESP_RETURN_ON_FALSE(question != NULL, ESP_ERR_INVALID_ARG, log_tag, "Invalid question");
    ESP_RETURN_ON_FALSE(jpeg_data != NULL, ESP_ERR_INVALID_ARG, log_tag, "Invalid JPEG data");
    ESP_RETURN_ON_FALSE(vision->explain_url[0] != '\0', ESP_ERR_INVALID_STATE, log_tag, "Explain URL is not configured");

    if (out_len != NULL) {
        *out_len = 0;
    }
    if (out_buf != NULL && buf_size > 0) {
        out_buf[0] = '\0';
    }

    esp_xiaozhi_chat_board_info_t board_info = {0};
    esp_err_t ret = esp_xiaozhi_chat_get_board_info(&board_info);
    ESP_RETURN_ON_ERROR(ret, log_tag, "Failed to get board info");

    const size_t boundary_len = strlen(ESP_XIAOZHI_VISION_BOUNDARY);
    const size_t part1_len = snprintf(NULL, 0,
                                      "--%s\r\n"
                                      "Content-Disposition: form-data; name=\"question\"\r\n"
                                      "\r\n"
                                      "%s\r\n",
                                      ESP_XIAOZHI_VISION_BOUNDARY, question);
    const size_t part2_len = snprintf(NULL, 0,
                                      "--%s\r\n"
                                      "Content-Disposition: form-data; name=\"file\"; filename=\"%s\"\r\n"
                                      "Content-Type: image/jpeg\r\n"
                                      "\r\n",
                                      ESP_XIAOZHI_VISION_BOUNDARY, filename);
    const size_t footer_len = boundary_len + 8;
    const size_t body_len = part1_len + part2_len + jpeg_len + footer_len;

    uint8_t *body = (uint8_t *)heap_caps_calloc_prefer(1, body_len, 2,
                                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                                       MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    ESP_RETURN_ON_FALSE(body != NULL, ESP_ERR_NO_MEM, log_tag, "Failed to allocate HTTP body");

    uint8_t *cursor = body;
    int written = snprintf((char *)cursor, part1_len + 1,
                           "--%s\r\n"
                           "Content-Disposition: form-data; name=\"question\"\r\n"
                           "\r\n"
                           "%s\r\n",
                           ESP_XIAOZHI_VISION_BOUNDARY, question);
    if (written < 0 || (size_t)written != part1_len) {
        heap_caps_free(body);
        return ESP_FAIL;
    }
    cursor += part1_len;

    written = snprintf((char *)cursor, part2_len + 1,
                       "--%s\r\n"
                       "Content-Disposition: form-data; name=\"file\"; filename=\"%s\"\r\n"
                       "Content-Type: image/jpeg\r\n"
                       "\r\n",
                       ESP_XIAOZHI_VISION_BOUNDARY, filename);
    if (written < 0 || (size_t)written != part2_len) {
        heap_caps_free(body);
        return ESP_FAIL;
    }
    cursor += part2_len;

    memcpy(cursor, jpeg_data, jpeg_len);
    cursor += jpeg_len;
    memcpy(cursor, "\r\n--", 4);
    cursor += 4;
    memcpy(cursor, ESP_XIAOZHI_VISION_BOUNDARY, boundary_len);
    cursor += boundary_len;
    memcpy(cursor, "--\r\n", 4);
    cursor += 4;

    esp_xiaozhi_vision_response_t resp_ctx = {
        .buf = out_buf,
        .size = buf_size,
        .len = 0,
    };

    esp_http_client_config_t config = {
        .url = vision->explain_url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 10000,
        .buffer_size = 2048,
        .buffer_size_tx = 2048,
        .event_handler = esp_xiaozhi_vision_http_event_handler,
        .user_data = (out_buf != NULL && buf_size > 0) ? &resp_ctx : NULL,
        .crt_bundle_attach = esp_crt_bundle_attach,
        // 设备只有 IPv4 网络时，避免 DNS 返回 AAAA 后连接一直停在 EINPROGRESS。
        .addr_type = HTTP_ADDR_TYPE_INET,
    };
    char content_type[96];
    char authorization[ESP_XIAOZHI_VISION_EXPLAIN_TOKEN_LEN + 8];
    snprintf(content_type, sizeof(content_type), "multipart/form-data; boundary=%s", ESP_XIAOZHI_VISION_BOUNDARY);

    const bool is_http = strncmp(vision->explain_url, "http://", 7) == 0;
    // 官方视觉服务同时支持 443；优先走 HTTPS，避开热点/运营商对 80 端口的
    // 不稳定限速或拦截。其他自定义 http 地址保持 http 优先。
    const bool prefer_https = is_http && (strstr(vision->explain_url, "api.xiaozhi.me") != NULL);
    char https_url[ESP_XIAOZHI_VISION_EXPLAIN_URL_LEN];
    bool https_url_ok = false;
    if (is_http) {
        int written_url = snprintf(https_url, sizeof(https_url), "https://%s", vision->explain_url + 7);
        https_url_ok = (written_url > 0 && (size_t)written_url < sizeof(https_url));
    }

    const int max_attempts = 2;
    ret = ESP_FAIL;
    for (int attempt = 0; attempt < max_attempts; ++attempt) {
        if (out_len != NULL) {
            *out_len = 0;
        }
        if (out_buf != NULL && buf_size > 0) {
            out_buf[0] = '\0';
        }
        resp_ctx.len = 0;
        // 已知官方地址先试 HTTPS，失败再回退 HTTP；其他 http 地址先 http 后 https。
        const bool use_https = is_http && https_url_ok &&
                               ((prefer_https && attempt == 0) || (!prefer_https && attempt == 1));
        config.url = use_https ? https_url : vision->explain_url;
        ESP_LOGI(log_tag, "Explain request using %s", use_https ? "HTTPS" : "HTTP");

        esp_http_client_handle_t client = esp_http_client_init(&config);
        if (client == NULL) {
            ret = ESP_FAIL;
            break;
        }

        esp_http_client_set_header(client, "Content-Type", content_type);
        esp_http_client_set_header(client, "Device-Id", board_info.mac_address);
        esp_http_client_set_header(client, "Client-Id", board_info.uuid);
        if (vision->explain_token[0] != '\0') {
            snprintf(authorization, sizeof(authorization), "Bearer %s", vision->explain_token);
            esp_http_client_set_header(client, "Authorization", authorization);
        }
        esp_http_client_set_post_field(client, (const char *)body, (int)(cursor - body));

        ret = esp_http_client_perform(client);
        int status_code = esp_http_client_get_status_code(client);
        esp_http_client_cleanup(client);

        if (ret == ESP_OK && status_code == 200) {
            if (out_len != NULL) {
                *out_len = resp_ctx.len;
            }
            break;
        }
        if (ret == ESP_OK && status_code != 200) {
            ESP_LOGE(log_tag, "Explain HTTP status=%d", status_code);
            // 先试 HTTPS 时，若该路径返回 404/5xx 等，仍尝试回退到另一种协议；
            // 避免因为 https 虚拟主机没有该路径而直接放弃本来可用的 http 路径。
            if (attempt + 1 < max_attempts && is_http && https_url_ok) {
                const char *next_scheme = prefer_https ? "over HTTP" : "over HTTPS";
                ESP_LOGW(log_tag, "Explain HTTP status=%d, retry %s", status_code, next_scheme);
                vTaskDelay(pdMS_TO_TICKS(200));
                ret = ESP_FAIL;
                continue;
            }
            ret = ESP_FAIL;
            break;
        }
        // 只要还有另一种协议地址，即使 HTTPS 首次失败原因是证书/TLS 非典型错误，
        // 也必须回退到原 http 地址，避免把原本可用的链路直接判死。
        if (attempt + 1 < max_attempts &&
            ((is_http && https_url_ok) || esp_xiaozhi_vision_http_retryable(ret))) {
            const char *next_scheme = (is_http && https_url_ok)
                                          ? (prefer_https ? "over HTTP" : "over HTTPS")
                                          : "same URL";
            ESP_LOGW(log_tag, "Explain HTTP attempt %d failed: %s, retry %s", attempt + 1,
                     esp_err_to_name(ret), next_scheme);
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        break;
    }

    heap_caps_free(body);

    return ret;
}
