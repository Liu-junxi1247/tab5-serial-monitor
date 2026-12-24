/**
 * @file wifi_manager.h
 * @brief Tab5 ESP32-C6 Wi-Fi station 管理，凭据保存在 NVS。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t wifi_manager_init(void);

/** 保存 SSID/密码并立即发起连接；凭据存入 NVS。 */
esp_err_t wifi_manager_set_credentials(const char *ssid, const char *password);

/** 读取 NVS 中已保存的凭据，供设置页回填。 */
bool wifi_manager_get_credentials(char *ssid, size_t ssid_cap,
                                 char *password, size_t password_cap);

bool wifi_manager_is_connected(void);
bool wifi_manager_has_credentials(void);

/** 打开/关闭 Wi-Fi 射频和 STA；每次开机默认关闭，不持久化开关状态。 */
esp_err_t wifi_manager_set_enabled(bool enabled);
bool wifi_manager_is_enabled(void);
/** 读取并清除一次连接失败标志（由 UI 触发关闭开关）。 */
bool wifi_manager_take_connect_failure(void);

/** 获取 "未配置/连接中/已连接 SSID/连接失败" 状态文字。 */
void wifi_manager_get_status(char *dst, size_t cap);

#ifdef __cplusplus
}
#endif
