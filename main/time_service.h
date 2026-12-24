/**
 * @file time_service.h
 * @brief 板载 RX8130 RTC、SNTP 网络校时和时间格式。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 设置时区并从 RX8130 恢复系统时间（无效时等待 SNTP）。 */
void time_service_init_rtc(void);

/** 启动 Wi-Fi 和 SNTP；联网成功后把网络时间写入 RTC。 */
esp_err_t time_service_init_network(void);

/** 系统时间是否已经可信（RTC 或 SNTP）。 */
bool time_service_time_valid(void);

/** 当前 UTC 毫秒时间戳；未校时时返回 0。 */
uint64_t time_service_now_ms(void);

/** 把当前本地时间格式化为 "YYYY-MM-DD HH:MM:SS"；未校时时写 "未同步"。 */
void time_service_format_now(char *dst, size_t cap);

/** 直接读取 RX8130 并格式化为本地时间 "YYYY-MM-DD HH:MM:SS"；失败写 "--"。 */
bool time_service_format_rtc(char *dst, size_t cap);

/** 是否曾经成功完成过至少一次网络校时（持久化在 NVS）。 */
bool time_service_was_synced(void);

#ifdef __cplusplus
}
#endif
