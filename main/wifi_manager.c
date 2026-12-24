/**
 * @file wifi_manager.c
 * @brief Tab5 的 Wi-Fi STA，通过 ESP-Hosted SDIO 使用板载 ESP32-C6。
 *
 * 凭据使用 ESP-IDF NVS，不写进固件，也不在日志里输出密码。
 */

#include "wifi_manager.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "esp_err.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs_flash.h"

static const char *TAG = "wifi";

#define WIFI_NVS_NAMESPACE   "wifi_cfg"
#define WIFI_NVS_SSID        "ssid"
#define WIFI_NVS_PASS        "pass"
#define WIFI_RETRY_MS        2000

static SemaphoreHandle_t s_lock;
static esp_timer_handle_t s_retry_timer;
static esp_netif_t *s_netif;
static char s_ssid[33];
static char s_pass[65];
static char s_status[96];
static volatile bool s_initialized;
static volatile bool s_has_credentials;
static volatile bool s_connected;
static volatile bool s_started;
static volatile bool s_enabled;
static volatile bool s_connect_failed;

static void set_status(const char *fmt, ...)
{
    char buf[sizeof(s_status)];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (s_lock != NULL) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    strlcpy(s_status, buf, sizeof(s_status));
    if (s_lock != NULL) {
        xSemaphoreGive(s_lock);
    }
}

static esp_err_t load_credentials(void)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(WIFI_NVS_NAMESPACE, NVS_READONLY, &nvs);
    if (err != ESP_OK) {
        s_ssid[0] = '\0';
        s_pass[0] = '\0';
        s_has_credentials = false;
        return ESP_ERR_NOT_FOUND;
    }
    size_t ssid_len = sizeof(s_ssid);
    size_t pass_len = sizeof(s_pass);
    s_ssid[0] = '\0';
    s_pass[0] = '\0';
    (void)nvs_get_str(nvs, WIFI_NVS_SSID, s_ssid, &ssid_len);
    (void)nvs_get_str(nvs, WIFI_NVS_PASS, s_pass, &pass_len);
    nvs_close(nvs);
    s_has_credentials = s_ssid[0] != '\0';
    return s_has_credentials ? ESP_OK : ESP_ERR_NOT_FOUND;
}

static esp_err_t save_credentials(const char *ssid, const char *pass)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(WIFI_NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(nvs, WIFI_NVS_SSID, ssid);
    if (err == ESP_OK) {
        err = nvs_set_str(nvs, WIFI_NVS_PASS, pass);
    }
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    return err;
}

static void retry_timer_cb(void *arg)
{
    (void)arg;
    if (s_enabled && s_has_credentials && !s_connected) {
        (void)esp_wifi_connect();
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (s_enabled && s_has_credentials) {
            (void)esp_wifi_connect();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        if (s_enabled) {
            set_status("正在获取 IP");
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        s_connected = false;
        if (s_enabled && s_has_credentials) {
            /* 连接失败由 UI 读取后关闭 WiFi 开关，不再后台无限重试。 */
            s_connect_failed = true;
            set_status("连接失败");
        } else if (!s_enabled) {
            set_status("已关闭");
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        if (!s_enabled) {
            return;
        }
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)data;
        s_connected = true;
        set_status("已连接 %s", s_ssid[0] ? s_ssid : "Wi-Fi");
        ESP_LOGI(TAG, "connected, IP " IPSTR, IP2STR(&event->ip_info.ip));
    }
}

esp_err_t wifi_manager_init(void)
{
    if (s_initialized) {
        return ESP_OK;
    }
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
        if (s_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        (void)nvs_flash_erase();
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        return err;
    }
    (void)load_credentials();
    strlcpy(s_status, "已关闭", sizeof(s_status));
    s_enabled = false;
    s_started = false;
    s_connect_failed = false;

    err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }

    s_netif = esp_netif_create_default_wifi_sta();
    if (s_netif == NULL) {
        return ESP_ERR_NO_MEM;
    }

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&init_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_init failed: %s", esp_err_to_name(err));
        return err;
    }
    (void)esp_wifi_set_storage(WIFI_STORAGE_RAM);

    err = esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL);
    if (err != ESP_OK) {
        return err;
    }
    err = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL);
    if (err != ESP_OK) {
        return err;
    }

    const esp_timer_create_args_t timer_args = {
        .callback = retry_timer_cb,
        .arg = NULL,
        .name = "wifi_retry",
    };
    (void)esp_timer_create(&timer_args, &s_retry_timer);

    err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err != ESP_OK) {
        return err;
    }
    if (s_has_credentials) {
        wifi_config_t sta = {0};
        strlcpy((char *)sta.sta.ssid, s_ssid, sizeof(sta.sta.ssid));
        strlcpy((char *)sta.sta.password, s_pass, sizeof(sta.sta.password));
        sta.sta.threshold.authmode = s_pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
        sta.sta.pmf_cfg.capable = true;
        err = esp_wifi_set_config(WIFI_IF_STA, &sta);
        if (err != ESP_OK) {
            return err;
        }
    }
    s_initialized = true;
    return ESP_OK;
}

esp_err_t wifi_manager_set_enabled(bool enabled)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_enabled == enabled) {
        return ESP_OK;
    }
    s_connect_failed = false;
    s_enabled = enabled;
    if (enabled) {
        set_status(s_has_credentials ? "正在启动..." : "未配置");
        if (!s_started) {
            esp_err_t err = esp_wifi_start();
            if (err != ESP_OK) {
                s_enabled = false;
                set_status("启动失败");
                return err;
            }
            s_started = true;
        }
        if (s_has_credentials) {
            (void)esp_wifi_connect();
        }
    } else {
        s_connected = false;
        if (s_retry_timer != NULL) {
            (void)esp_timer_stop(s_retry_timer);
        }
        if (s_started) {
            (void)esp_wifi_disconnect();
            (void)esp_wifi_stop();
            s_started = false;
        }
        set_status("已关闭");
    }
    return ESP_OK;
}

bool wifi_manager_is_enabled(void)
{
    return s_enabled;
}

bool wifi_manager_take_connect_failure(void)
{
    bool failed = s_connect_failed;
    s_connect_failed = false;
    return failed;
}

esp_err_t wifi_manager_set_credentials(const char *ssid, const char *password)
{
    if (ssid == NULL || ssid[0] == '\0' || strlen(ssid) > 32 ||
        password == NULL || strlen(password) > 64) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = save_credentials(ssid, password);
    if (err != ESP_OK) {
        return err;
    }
    if (s_lock != NULL) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    strlcpy(s_ssid, ssid, sizeof(s_ssid));
    strlcpy(s_pass, password, sizeof(s_pass));
    if (s_lock != NULL) {
        xSemaphoreGive(s_lock);
    }
    s_has_credentials = true;
    s_connected = false;
    s_connect_failed = false;
    if (!s_enabled) {
        set_status("已保存，Wi-Fi 未开启");
        return ESP_OK;
    }
    set_status("正在连接...");

    wifi_config_t sta = {0};
    strlcpy((char *)sta.sta.ssid, ssid, sizeof(sta.sta.ssid));
    strlcpy((char *)sta.sta.password, password, sizeof(sta.sta.password));
    sta.sta.threshold.authmode = password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    sta.sta.pmf_cfg.capable = true;

    (void)esp_wifi_disconnect();
    (void)esp_timer_stop(s_retry_timer);
    err = esp_wifi_set_config(WIFI_IF_STA, &sta);
    if (err != ESP_OK) {
        set_status("配置失败");
        return err;
    }
    err = esp_wifi_connect();
    if (err != ESP_OK) {
        set_status("连接启动失败");
        return err;
    }
    return ESP_OK;
}

bool wifi_manager_get_credentials(char *ssid, size_t ssid_cap,
                                 char *password, size_t password_cap)
{
    if (ssid != NULL && ssid_cap > 0) {
        ssid[0] = '\0';
    }
    if (password != NULL && password_cap > 0) {
        password[0] = '\0';
    }
    if (!s_has_credentials) {
        return false;
    }
    if (s_lock != NULL) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    if (ssid != NULL && ssid_cap > 0) {
        strlcpy(ssid, s_ssid, ssid_cap);
    }
    if (password != NULL && password_cap > 0) {
        strlcpy(password, s_pass, password_cap);
    }
    if (s_lock != NULL) {
        xSemaphoreGive(s_lock);
    }
    return true;
}

bool wifi_manager_is_connected(void)
{
    return s_connected;
}

bool wifi_manager_has_credentials(void)
{
    return s_has_credentials;
}

void wifi_manager_get_status(char *dst, size_t cap)
{
    if (dst == NULL || cap == 0) {
        return;
    }
    dst[0] = '\0';
    if (s_lock != NULL) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    strlcpy(dst, s_status, cap);
    if (s_lock != NULL) {
        xSemaphoreGive(s_lock);
    }
}
