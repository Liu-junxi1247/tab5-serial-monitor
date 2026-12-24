/**
 * @file board_tab5.h
 * @brief M5Stack Tab5 板级初始化接口。
 *
 * 负责 ST7123 MIPI-DSI 屏幕、ST7123 触摸、背光和 LVGL 显示/输入驱动。
 * 业务层只需要调用 board_init() 和 board_lvgl_init()，再按需设置背光。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include "esp_err.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ST7123 面板的原生扫描方向是竖屏 720x1280，旋转后逻辑界面为 1280x720。 */
#define BOARD_LCD_NATIVE_W 720
#define BOARD_LCD_NATIVE_H 1280
#define BOARD_LCD_H_RES     1280
#define BOARD_LCD_V_RES     720
#define BOARD_BACKLIGHT_DEFAULT 80

/**
 * @brief 初始化 I2C 扩展器、屏幕复位、DSI 面板、背光 PWM 和触摸。
 *
 * 初始化完成后背光保持关闭，避免上电时显示未初始化的 framebuffer 花屏。
 * @return ESP_OK 成功；其他值表示具体硬件初始化失败。
 */
esp_err_t board_init(void);

/**
 * @brief 初始化 LVGL、注册显示/触摸设备，并启动 1 ms tick。
 *
 * 必须在 board_init() 成功后调用，且只能调用一次。
 */
esp_err_t board_lvgl_init(void);

/**
 * @brief 设置背光亮度。
 * @param percent 0~100，超过 100 按 100 处理。
 */
void board_set_backlight(uint8_t percent);

/** @brief 返回触摸初始化时是否成功探测到 ST7123。 */
bool board_touch_present(void);

/** @brief 初始化板载 RX8130 RTC（I2C 0x32）。 */
esp_err_t board_rtc_init(void);

/** @brief 读取 RTC 时间（UTC）；RTC 未初始化或寄存器日期时间无效时返回 false。 */
bool board_rtc_read(struct tm *utc);

/** @brief 把 UTC 时间写入 RTC 并清除掉电标志。 */
esp_err_t board_rtc_write(const struct tm *utc);

#ifdef __cplusplus
}
#endif
