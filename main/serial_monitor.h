/**
 * @file serial_monitor.h
 * @brief 便携串口监视器的串口引擎接口。
 *
 * UART1 固定映射到 Tab5 PORT.A 的 GPIO53(RX) / GPIO54(TX)。
 * 接收中断/任务只负责搬运字节，文本解析和 UI 更新都在 LVGL 任务里完成。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Tab5 PORT.A：GPIO53=SDA/RX，GPIO54=SCL/TX。 */
#define SERIAL_MONITOR_RX_PIN 53
#define SERIAL_MONITOR_TX_PIN 54

/** 帧格式；顺序必须和 UI 下拉框选项一致。 */
typedef enum {
    SERIAL_FRAME_8N1 = 0,
    SERIAL_FRAME_8E1,
    SERIAL_FRAME_8O1,
    SERIAL_FRAME_7E1,
    SERIAL_FRAME_7O1,
    SERIAL_FRAME_8N2,
    SERIAL_FRAME_COUNT
} serial_frame_t;

/** UI 状态栏使用的统计快照。 */
typedef struct {
    uint32_t rx_bytes;       /* 累计接收字节 */
    uint32_t tx_bytes;       /* 累计发送字节 */
    uint32_t dropped_bytes;  /* 由于接收环形缓冲满而丢弃的字节 */
    uint32_t baud;           /* 当前波特率 */
    serial_frame_t frame;    /* 当前帧格式 */
    bool enabled;            /* UART 接收是否开启 */
    bool hex_mode;           /* 当前是否处于 HEX Dump 模式 */
    bool paused;             /* 是否冻结显示（后台仍接收） */
} serial_stats_t;

/** 初始化 UART1、接收环形缓冲和串口接收任务。 */
esp_err_t serial_monitor_init(void);

/**
 * 从接收环形缓冲取出字节并解析成终端行。
 * 只能在 LVGL/UI 任务中调用，避免和终端行缓冲并发。
 * @return 本次是否有新数据被处理。
 */
bool serial_monitor_process(void);

/**
 * 把最近日志渲染到 dst（自动补 NUL）。
 * @param dst        输出缓冲
 * @param capacity   dst 字节数
 * @param timestamps 是否在每行前加 [分:秒.毫秒]
 * @return 实际写入的字符数（不含结尾 NUL）
 */
size_t serial_monitor_snapshot(char *dst, size_t capacity, bool timestamps,
                               uint32_t *out_total, uint32_t *out_count);

/** 终端行内容版本号；解析任务每新增/清空一行就递增。 */
uint32_t serial_monitor_get_line_version(void);

/** 清空显示内容，但不清空 UART 硬件 FIFO。 */
void serial_monitor_clear(void);

/** 切换 ASCII/HEX Dump；切换时会清空当前日志。 */
void serial_monitor_set_hex(bool enabled);
bool serial_monitor_is_hex(void);

/** 冻结/恢复显示；paused=true 时仍会解析数据，只是不刷新屏幕。 */
void serial_monitor_set_paused(bool paused);
bool serial_monitor_is_paused(void);

/** 动态修改波特率/帧格式，返回是否成功。 */
bool serial_monitor_set_baud(uint32_t baud);
bool serial_monitor_set_frame(serial_frame_t frame);
const char *serial_monitor_frame_name(serial_frame_t frame);

/** 开启/关闭 UART 接收。关闭时丢弃硬件和软件接收缓冲。 */
void serial_monitor_set_enabled(bool enabled);
bool serial_monitor_is_enabled(void);

/** 通过 UART1 TX 发送数据，并累加 TX 统计。 */
void serial_monitor_send(const void *data, size_t len);

/** 向终端追加一条系统消息（自动去尾部换行），只能在 UI 任务调用。 */
void serial_monitor_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/** 获取当前统计快照。 */
serial_stats_t serial_monitor_get_stats(void);

/** 把字节数格式化成 B/KB/MB 字符串，供 UI 使用。 */
void serial_monitor_format_bytes(char *dst, size_t cap, uint32_t bytes);

#ifdef __cplusplus
}
#endif
