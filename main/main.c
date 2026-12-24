/**
 * @file main.c
 * @brief 应用入口：板级初始化、串口初始化、LVGL 任务。
 *
 * 任务划分：
 *   - app_main：依次初始化硬件和 LVGL，然后创建 UI 任务后退出；
 *   - lvgl_task：绑核 1，负责 UI、触摸、串口字节解析和刷屏；
 *   - uart_rx_task：由 serial_monitor_init() 创建，绑核 0，只搬运 UART 数据；
 *   - esp_timer：提供 1 ms LVGL tick。
 */

#include "esp_err.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"

#include "board_tab5.h"
#include "serial_monitor.h"
#include "time_service.h"
#include "ui.h"

static const char *TAG = "app";

/**
 * LVGL/UI 主循环。
 *
 * 先画完第一帧再打开背光，避免上电花屏；之后每轮：
 *   1. ui_update() 处理串口解析和界面状态刷新；
 *   2. lv_timer_handler() 处理 LVGL 定时器/触摸/重绘；
 *   3. 按 LVGL 建议的剩余时间休眠，最多 20 ms，保证串口响应。
 */
static void lvgl_task(void *arg)
{
    (void)arg;

    ui_init();

    /* 先完成一次全屏绘制，再打开背光，避免用户看到 framebuffer 随机内容。 */
    (void)lv_timer_handler();
    vTaskDelay(pdMS_TO_TICKS(60));
    board_set_backlight(BOARD_BACKLIGHT_DEFAULT);

    while (true) {
        ui_update();

        uint32_t delay = lv_timer_handler();
        if (delay == 0) {
            delay = 1;
        } else if (delay > 20) {
            delay = 20;
        }
        vTaskDelay(pdMS_TO_TICKS(delay));
    }
}

/**
 * 应用入口。
 *
 * 初始化顺序不能交换：
 *   board_init()      先给屏幕/触摸供电、复位，建立 DSI 链路；
 *   serial_monitor_init() 启动 UART1 接收任务；
 *   board_lvgl_init() 再注册 LVGL 显示/触摸；
 *   ui_init()         由 LVGL 任务创建，确保所有对象都在同一任务上下文。
 */
void app_main(void)
{
    ESP_LOGI(TAG, "M5Stack Tab5 portable serial monitor");
    ESP_LOGI(TAG, "UART1 RX=GPIO53 TX=GPIO54, 115200 8N1");

    ESP_ERROR_CHECK(board_init());
    time_service_init_rtc();
    ESP_ERROR_CHECK(serial_monitor_init());
    ESP_ERROR_CHECK(board_lvgl_init());

    /* 32 KB 栈给 LVGL 大终端 label、键盘和 CJK 字体布局留余量；
     * 绑核 1 与串口任务隔离。 */
    BaseType_t ok = xTaskCreatePinnedToCore(lvgl_task, "lvgl", 32 * 1024, NULL, 5, NULL, 1);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "failed to create LVGL task");
    }

    /* 先启动 UI，再初始化 C6/Wi-Fi 和 SNTP，避免网络初始化拖慢首屏。 */
    if (time_service_init_network() != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi/SNTP not started; RTC timestamps remain available");
    }
}
