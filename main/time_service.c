/**
 * @file time_service.c
 * @brief RX8130 + SNTP 时间服务。
 *
 * RTC 内部保存 UTC；显示和串口时间戳通过 TZ=CST-8 转成北京时间。
 * 开机先读 RTC，联网后 SNTP 校准系统时间并回写 RTC，之后每分钟回写一次。
 */

#include "time_service.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "esp_log.h"
#include "esp_hosted.h"
#include "esp_sntp.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "board_tab5.h"
#include "wifi_manager.h"

static const char *TAG = "time";

#define APP_TIMEZONE    "CST-8"       /* UTC+8，无夏令时 */
#define APP_NTP_SERVER  "pool.ntp.org"

static bool s_time_initialized;
static bool s_network_initialized;
static bool s_synced_once;

/* 2024-01-01 UTC，早于此值认为是未校时的系统时钟。 */
static bool system_time_valid(time_t t)
{
    return t >= 1704067200;
}

/* 纯整数日历换算为 UTC epoch，不修改全局 TZ。 */
static int64_t days_from_civil(int year, unsigned month, unsigned day)
{
    year -= month <= 2;
    int era = (year >= 0 ? year : year - 399) / 400;
    unsigned yoe = (unsigned)(year - era * 400);
    unsigned doy = (153U * (month + (month > 2 ? -3 : 9)) + 2U) / 5U + day - 1U;
    unsigned doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;
    return (int64_t)era * 146097LL + (int64_t)doe - 719468LL;
}

static time_t utc_tm_to_time(const struct tm *utc)
{
    int year = utc->tm_year + 1900;
    int64_t days = days_from_civil(year, (unsigned)(utc->tm_mon + 1),
                                   (unsigned)utc->tm_mday);
    int64_t sec = days * 86400LL + utc->tm_hour * 3600LL +
                  utc->tm_min * 60LL + utc->tm_sec;
    return (time_t)sec;
}

static void load_synced_flag(void)
{
    nvs_handle_t nvs;
    s_synced_once = false;
    if (nvs_open("time_cfg", NVS_READONLY, &nvs) == ESP_OK) {
        uint8_t value = 0;
        if (nvs_get_u8(nvs, "synced", &value) == ESP_OK && value != 0) {
            s_synced_once = true;
        }
        nvs_close(nvs);
    }
}

static void save_synced_flag(void)
{
    nvs_handle_t nvs;
    if (nvs_open("time_cfg", NVS_READWRITE, &nvs) != ESP_OK) {
        return;
    }
    (void)nvs_set_u8(nvs, "synced", 1);
    (void)nvs_commit(nvs);
    nvs_close(nvs);
}

void time_service_init_rtc(void)
{
    setenv("TZ", APP_TIMEZONE, 1);
    tzset();
    if (s_time_initialized) {
        return;
    }
    s_time_initialized = true;
    if (nvs_flash_init() == ESP_OK) {
        load_synced_flag();
    }

    struct tm rtc_utc;
    if (board_rtc_read(&rtc_utc)) {
        time_t t = utc_tm_to_time(&rtc_utc);
        if (system_time_valid(t)) {
            struct timeval tv = {.tv_sec = t, .tv_usec = 0};
            (void)settimeofday(&tv, NULL);
            ESP_LOGI(TAG, "system time restored from RX8130");
        }
    } else {
        ESP_LOGW(TAG, "RTC time invalid; timestamps wait for SNTP");
    }
}

static void sntp_sync_cb(struct timeval *tv)
{
    time_t t = (tv != NULL) ? tv->tv_sec : time(NULL);
    struct tm utc;
    gmtime_r(&t, &utc);
    if (board_rtc_write(&utc) == ESP_OK) {
        s_synced_once = true;
        save_synced_flag();
        ESP_LOGI(TAG, "SNTP synced, RTC updated");
    } else {
        ESP_LOGW(TAG, "SNTP synced, but RTC write failed");
    }
}

static void rtc_periodic_task(void *arg)
{
    (void)arg;
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(60000));
        if (!time_service_time_valid()) {
            continue;
        }
        time_t now = time(NULL);
        struct tm utc;
        gmtime_r(&now, &utc);
        (void)board_rtc_write(&utc);
    }
}

esp_err_t time_service_init_network(void)
{
    if (s_network_initialized) {
        return ESP_OK;
    }

    /* ESP-Hosted 的 constructor 已禁用；等板级 WLAN_PWR_EN 上电后再初始化 C6。 */
    int hosted_err = esp_hosted_init();
    if (hosted_err != 0) {
        ESP_LOGW(TAG, "ESP-Hosted init failed: %d", hosted_err);
        return ESP_FAIL;
    }

    esp_err_t err = wifi_manager_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi init failed: %s", esp_err_to_name(err));
        return err;
    }

    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, APP_NTP_SERVER);
    esp_sntp_set_time_sync_notification_cb(sntp_sync_cb);
    esp_sntp_init();
    s_network_initialized = true;

    xTaskCreatePinnedToCore(rtc_periodic_task, "rtc_sync", 4096, NULL, 3, NULL, 0);
    return ESP_OK;
}

bool time_service_time_valid(void)
{
    return system_time_valid(time(NULL));
}

uint64_t time_service_now_ms(void)
{
    struct timeval tv;
    if (gettimeofday(&tv, NULL) != 0 || !system_time_valid(tv.tv_sec)) {
        return 0;
    }
    return (uint64_t)tv.tv_sec * 1000ULL + (uint64_t)(tv.tv_usec / 1000);
}

void time_service_format_now(char *dst, size_t cap)
{
    if (dst == NULL || cap == 0) {
        return;
    }
    time_t now = time(NULL);
    if (!system_time_valid(now)) {
        snprintf(dst, cap, "未同步");
        return;
    }
    struct tm local;
    localtime_r(&now, &local);
    strftime(dst, cap, "%Y-%m-%d %H:%M:%S", &local);
}

bool time_service_format_rtc(char *dst, size_t cap)
{
    if (dst == NULL || cap == 0) {
        return false;
    }
    struct tm rtc_utc;
    if (!board_rtc_read(&rtc_utc)) {
        snprintf(dst, cap, "--");
        return false;
    }
    time_t t = utc_tm_to_time(&rtc_utc);
    struct tm local;
    if (localtime_r(&t, &local) == NULL) {
        snprintf(dst, cap, "--");
        return false;
    }
    strftime(dst, cap, "%Y-%m-%d %H:%M:%S", &local);
    return true;
}

bool time_service_was_synced(void)
{
    return s_synced_once;
}
