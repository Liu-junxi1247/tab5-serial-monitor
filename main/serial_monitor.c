/**
 * @file serial_monitor.c
 * @brief UART1 串口引擎：接收、ANSI 清理、行缓冲、HEX Dump、发送。
 *
 * 数据流：
 *   UART 中断 -> UART 驱动事件队列 -> uart_rx_task (core0)
 *   -> 32 KB StreamBuffer -> uart_parse_task (core0) -> 文本/HEX 解析 -> 行缓冲
 *   -> LVGL 任务 (core1) 只比较行版本号并取快照更新 lv_label。
 *
 * 这样拆分的目的是：
 *   1. 高波特率下由高优先级任务尽快搬走硬件 FIFO，避免丢字节；
 *   2. 字节解析不再占用 LVGL 核，字多时 UI 仍能响应触摸；
 *   3. 行缓冲用互斥锁保护，解析和快照不会读到半更新的环形缓冲。
 *
 * 注意：GPIO53/54 同时是 PORT.A 的 I2C 引脚，本工程把它们复用为 UART1。
 */

#include "serial_monitor.h"
#include "time_service.h"

#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "driver/uart.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"

static const char *TAG = "serial";

#define MON_UART            UART_NUM_1
#define MON_RX_PIN          SERIAL_MONITOR_RX_PIN
#define MON_TX_PIN          SERIAL_MONITOR_TX_PIN

/* UART 驱动自己的 FIFO/环形缓冲；接收任务会尽快搬到 MON_STREAM_SIZE。 */
#define MON_UART_RX_BUF     8192
#define MON_UART_TX_BUF     4096

/* 跨任务缓冲：UART 任务写入，LVGL 任务读取。32 KB 可覆盖数帧渲染时间。 */
#define MON_STREAM_SIZE     (32 * 1024)

/* 解析任务单次最多处理 4 KB，处理完让出 CPU 给 UART 接收任务。 */
#define MON_PROCESS_MAX     (4 * 1024)

/* 终端保留最近 80 行，每行最多 191 个字符（+ NUL）。 */
#define TERM_MAX_LINES      80
#define TERM_LINE_LEN       192
#define TERM_TX_CHUNK       16  /* HEX Dump 每行 16 字节 */

typedef enum {
    LINE_RX = 0,   /* 串口收到的数据 */
    LINE_SYSTEM,   /* 波特率切换、模式切换等系统消息 */
} line_kind_t;

typedef struct {
    char text[TERM_LINE_LEN];  /* NUL 结尾的显示文本 */
    uint64_t timestamp_ms;     /* UTC 毫秒；未校时时为开机毫秒 */
    uint16_t len;              /* 实际字符数，不含 NUL */
    uint8_t kind;              /* line_kind_t，预留给颜色/过滤 */
} term_line_t;

/* 用于剥离 ANSI 转义序列的小状态机。 */
typedef enum {
    ANSI_NORMAL = 0,  /* 普通文本 */
    ANSI_ESC,         /* 收到 ESC */
    ANSI_CSI,         /* ESC [ ... 最终字节 */
    ANSI_OSC,         /* ESC ] ... BEL 或 ST */
    ANSI_OSC_ESC,     /* OSC 内部收到 ESC，等待反斜杠 */
} ansi_state_t;

/* 已完成行的环形缓冲：s_line_head 指向下一条写入位置。 */
static term_line_t *s_lines;
static size_t s_line_head;
static size_t s_line_count;
static uint32_t s_line_total;

/* 当前正在接收、还没有遇到换行符的半行。 */
static char s_current[TERM_LINE_LEN];
static size_t s_current_len;
static uint64_t s_current_ts;

/* HEX 模式：当前 16 字节块、偏移和起始时间。 */
static char s_hex_line[TERM_LINE_LEN];
static uint8_t s_hex_buf[TERM_TX_CHUNK];
static size_t s_hex_len;
static uint32_t s_hex_line_start;
static uint32_t s_hex_offset;
static uint64_t s_hex_ts;

/* 文本解析状态：ANSI 转义、CRLF 去重、UTF-8 占位。 */
static ansi_state_t s_ansi;
static bool s_last_cr;

/* UTF-8 多字节解码状态，最多 4 字节。 */
static uint8_t s_utf8_buf[4];
static uint8_t s_utf8_len;
static uint8_t s_utf8_need;

/* 跨任务接收通道和统计。RX/TX/丢弃计数使用 C11 原子变量。 */
static StreamBufferHandle_t s_rx_stream;
static QueueHandle_t s_uart_queue;
static TaskHandle_t s_uart_task;
static TaskHandle_t s_parse_task;

/* 解析任务和 LVGL 任务都会访问行缓冲，读写必须串行化。 */
static SemaphoreHandle_t s_lock;

/* 每次新增/清空终端行递增，UI 只比较版本号，不参与字节解析。 */
static volatile uint32_t s_line_version;
static atomic_uint s_rx_bytes;
static atomic_uint s_tx_bytes;
static atomic_uint s_dropped_bytes;
static bool s_hex_mode;
static bool s_paused;
static volatile bool s_enabled = true;
static uint32_t s_baud = 115200;
static serial_frame_t s_frame = SERIAL_FRAME_8N1;

/* 优先使用 RTC/SNTP 墙钟；未校时时回退到开机毫秒，仅用于内部排序。 */
static uint64_t now_ms(void)
{
    uint64_t wall = time_service_now_ms();
    if (wall != 0) {
        return wall;
    }
    return (uint64_t)(esp_timer_get_time() / 1000);
}

/* 安全的字符串追加：按 cap 截断并始终补 NUL。 */
static void append_to(char *dst, size_t cap, size_t *used, const char *src, size_t len)
{
    if (*used + 1 >= cap) {
        return;
    }
    size_t room = cap - 1 - *used;
    if (len > room) {
        len = room;
    }
    memcpy(dst + *used, src, len);
    *used += len;
    dst[*used] = '\0';
}

/**
 * 把一行写入环形缓冲；超过 80 行时自动覆盖最旧的一行。
 * 空行也会保留，以维持串口日志中的空行格式。
 * 调用者必须持有 s_lock。
 */
static void add_line(const char *text, size_t len, uint64_t timestamp_ms, line_kind_t kind)
{
    if (s_lines == NULL) {
        return;
    }
    if (len >= TERM_LINE_LEN) {
        len = TERM_LINE_LEN - 1;
    }

    term_line_t *line = &s_lines[s_line_head];
    if (len > 0) {
        memcpy(line->text, text, len);
    }
    line->text[len] = '\0';
    line->len = (uint16_t)len;
    line->timestamp_ms = timestamp_ms;
    line->kind = (uint8_t)kind;

    s_line_head = (s_line_head + 1) % TERM_MAX_LINES;
    if (s_line_count < TERM_MAX_LINES) {
        s_line_count++;
    }
    s_line_total++;
    s_line_version++;
}

/* 把当前半行提交到环形缓冲，并开始新的一行。 */
static void commit_current(void)
{
    add_line(s_current, s_current_len, s_current_ts, LINE_RX);
    s_current_len = 0;
    s_current[0] = '\0';
    s_current_ts = now_ms();
}

/* 追加一个字符；行满时自动换行，避免超长行覆盖或截断。 */
static void append_current(char c)
{
    if (s_current_len >= TERM_LINE_LEN - 1) {
        commit_current();
    }
    if (s_current_len == 0) {
        s_current_ts = now_ms();
    }
    s_current[s_current_len++] = c;
    s_current[s_current_len] = '\0';
}

/* 把完整 UTF-8 序列作为一个整体追加，避免行尾截断在多字节序列中间。 */
static void append_utf8_bytes(const uint8_t *bytes, size_t len)
{
    if (s_current_len + len >= TERM_LINE_LEN) {
        commit_current();
    }
    for (size_t i = 0; i < len; ++i) {
        append_current((char)bytes[i]);
    }
}

/**
 * 消费 UTF-8 字节，验证成功后把原始 UTF-8 序列交给 LVGL。
 * @return true 表示该字节属于 UTF-8 序列并已处理；
 *         false 表示序列非法，调用者可以把该字节当作 ASCII/控制符再处理。
 */
static bool utf8_feed(uint8_t byte)
{
    if (s_utf8_need == 0) {
        uint8_t need;
        if (byte >= 0xC2 && byte <= 0xDF) {
            need = 1;
        } else if (byte >= 0xE0 && byte <= 0xEF) {
            need = 2;
        } else if (byte >= 0xF0 && byte <= 0xF4) {
            need = 3;
        } else {
            append_current('?');
            return true;
        }
        s_utf8_buf[0] = byte;
        s_utf8_len = 1;
        s_utf8_need = need;
        return true;
    }

    if ((byte & 0xC0) != 0x80) {
        /* 序列被截断：丢弃已缓存的字节，让调用者重新处理当前字节。 */
        s_utf8_need = 0;
        s_utf8_len = 0;
        append_current('?');
        return false;
    }

    s_utf8_buf[s_utf8_len++] = byte;
    s_utf8_need--;
    if (s_utf8_need == 0) {
        append_utf8_bytes(s_utf8_buf, s_utf8_len);
        s_utf8_len = 0;
    }
    return true;
}

/**
 * 普通文本模式的状态机入口。
 *
 * 支持：
 *   - ANSI CSI（ESC [ ...）和 OSC（ESC ] ...）序列剥离；
 *   - CR/LF/CRLF、退格、Tab；
 *   - Windows/Linux 串口日志常见的颜色码、清屏码；
 *   - 非法 UTF-8 的安全降级。
 */
static void text_feed(uint8_t byte)
{
    /* 先处理转义序列状态；这些状态下字节不会进入显示文本。 */
    if (s_ansi == ANSI_ESC) {
        if (byte == '[') {
            s_ansi = ANSI_CSI;
        } else if (byte == ']') {
            s_ansi = ANSI_OSC;
        } else {
            s_ansi = ANSI_NORMAL;
        }
        return;
    }
    if (s_ansi == ANSI_CSI) {
        if (byte >= 0x40 && byte <= 0x7E) {
            s_ansi = ANSI_NORMAL;
        }
        return;
    }
    if (s_ansi == ANSI_OSC) {
        if (byte == 0x07) {
            s_ansi = ANSI_NORMAL;
        } else if (byte == 0x1B) {
            s_ansi = ANSI_OSC_ESC;
        }
        return;
    }
    if (s_ansi == ANSI_OSC_ESC) {
        if (byte == '\\') {
            s_ansi = ANSI_NORMAL;
        } else if (byte != 0x1B) {
            s_ansi = ANSI_OSC;
        }
        return;
    }

    /* UTF-8 多字节序列必须先收完，不能被 ANSI/控制字符逻辑打断。 */
    if (s_utf8_need > 0) {
        if (utf8_feed(byte)) {
            return;
        }
    }

    if (byte == 0x1B) {
        s_ansi = ANSI_ESC;
        return;
    }
    if (byte == 0x9B) {
        s_ansi = ANSI_CSI;
        return;
    }
    if (byte >= 0x80) {
        (void)utf8_feed(byte);
        return;
    }

    /* 普通 ASCII 控制字符处理。 */
    switch (byte) {
    case '\r':
        /* 串口工具常用 \r 刷新进度行；这里直接提交为一行。 */
        commit_current();
        s_last_cr = true;
        s_ansi = ANSI_NORMAL;
        s_utf8_need = 0;
        s_utf8_len = 0;
        break;
    case '\n':
        /* 前面刚处理过 \r 时，\r\n 只算一个换行。 */
        if (!s_last_cr) {
            commit_current();
        }
        s_last_cr = false;
        s_ansi = ANSI_NORMAL;
        s_utf8_need = 0;
        s_utf8_len = 0;
        break;
    case '\b':
        if (s_current_len > 0) {
            s_current_len--;
            s_current[s_current_len] = '\0';
        }
        s_last_cr = false;
        break;
    case '\t': {
        size_t spaces = 4 - (s_current_len % 4);
        for (size_t i = 0; i < spaces; ++i) {
            append_current(' ');
        }
        s_last_cr = false;
        break;
    }
    default:
        if (byte >= 0x20 && byte != 0x7F) {
            append_current((char)byte);
            s_last_cr = false;
        }
        break;
    }
}

/**
 * 格式化一行 HEX Dump：
 *   00000000  xx xx xx xx xx xx xx xx  xx xx xx xx xx xx xx xx  |ASCII...|
 * 不足 16 字节时用空格补齐，使列宽保持稳定。
 */
static void format_timestamp_prefix(char *dst, size_t cap, uint64_t timestamp_ms);

static void format_hex_line(char *dst, size_t cap, const uint8_t *buf, size_t len,
                            uint32_t address, bool with_timestamp, uint64_t timestamp_ms)
{
    size_t used = 0;
    dst[0] = '\0';

    if (with_timestamp) {
        char prefix[32];
        format_timestamp_prefix(prefix, sizeof(prefix), timestamp_ms);
        used += (size_t)snprintf(dst + used, cap - used, "%s", prefix);
    }

    used += (size_t)snprintf(dst + used, cap - used, "%08lX  ", (unsigned long)address);
    for (size_t i = 0; i < TERM_TX_CHUNK; ++i) {
        if (i == 8) {
            used += (size_t)snprintf(dst + used, cap - used, " ");
        }
        if (i < len) {
            used += (size_t)snprintf(dst + used, cap - used, "%02X ", buf[i]);
        } else {
            used += (size_t)snprintf(dst + used, cap - used, "   ");
        }
    }
    used += (size_t)snprintf(dst + used, cap - used, " |");
    for (size_t i = 0; i < len; ++i) {
        char c = (buf[i] >= 0x20 && buf[i] <= 0x7E) ? (char)buf[i] : '.';
        used += (size_t)snprintf(dst + used, cap - used, "%c", c);
    }
    (void)snprintf(dst + used, cap - used, "|");
}

/* 提交当前 HEX 块（满 16 字节或模式切换时调用）。 */
static void commit_hex_line(void)
{
    if (s_hex_len == 0) {
        return;
    }
    format_hex_line(s_hex_line, sizeof(s_hex_line), s_hex_buf, s_hex_len,
                    s_hex_line_start, false, 0);
    add_line(s_hex_line, strlen(s_hex_line), s_hex_ts, LINE_RX);
    s_hex_len = 0;
    s_hex_line_start = s_hex_offset;
}

/* HEX 模式按字节累积，满 16 字节自动提交一行。 */
static void hex_feed(uint8_t byte)
{
    if (s_hex_len == 0) {
        s_hex_ts = now_ms();
        s_hex_line_start = s_hex_offset;
    }
    s_hex_buf[s_hex_len++] = byte;
    s_hex_offset++;
    if (s_hex_len == TERM_TX_CHUNK) {
        commit_hex_line();
    }
}

/* 生成 RTC/SNTP 本地时间前缀；2020 年以前视为未校时，不显示时间戳。 */
static void format_timestamp_prefix(char *dst, size_t cap, uint64_t timestamp_ms)
{
    if (dst == NULL || cap == 0) {
        return;
    }
    dst[0] = '\0';
    uint64_t sec = timestamp_ms / 1000ULL;
    /* 2020-01-01 之前/2100 之后都是未校时或异常值。 */
    if (sec < 1577836800ULL || sec > 4102444800ULL) {
        return;
    }
    time_t t = (time_t)sec;
    struct tm local;
    if (localtime_r(&t, &local) == NULL) {
        return;
    }
    (void)strftime(dst, cap, "[%H:%M:%S] ", &local);
}

/**
 * 把环形缓冲按“从旧到新”的顺序拼成一段连续文本。
 *
 * 除了已提交的 80 行，还会追加：
 *   - 文本模式下尚未换行的半行（例如串口提示符 "login:"）；
 *   - HEX 模式下尚未凑满 16 字节的半行。
 * 因此 UI 不需要等换行符就能看到实时输入。
 */
size_t serial_monitor_snapshot(char *dst, size_t capacity, bool timestamps,
                               uint32_t *out_total, uint32_t *out_count)
{
    if (dst == NULL || capacity == 0 || s_lines == NULL) {
        return 0;
    }
    if (s_lock == NULL || xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) {
        return 0;
    }
    if (out_total != NULL) *out_total = s_line_total;
    if (out_count != NULL) *out_count = (uint32_t)s_line_count;
    dst[0] = '\0';
    size_t used = 0;

    size_t start = (s_line_head + TERM_MAX_LINES - s_line_count) % TERM_MAX_LINES;
    for (size_t i = 0; i < s_line_count; ++i) {
        const term_line_t *line = &s_lines[(start + i) % TERM_MAX_LINES];
        if (timestamps) {
            char prefix[32];
            format_timestamp_prefix(prefix, sizeof(prefix), line->timestamp_ms);
            append_to(dst, capacity, &used, prefix, strlen(prefix));
        }
        append_to(dst, capacity, &used, line->text, line->len);
        append_to(dst, capacity, &used, "\n", 1);
        if (used + 2 >= capacity) {
            xSemaphoreGive(s_lock);
            return used;
        }
    }

    if (s_hex_mode) {
        if (s_hex_len > 0) {
            format_hex_line(s_hex_line, sizeof(s_hex_line), s_hex_buf, s_hex_len,
                            s_hex_line_start, timestamps, s_hex_ts);
            append_to(dst, capacity, &used, s_hex_line, strlen(s_hex_line));
            append_to(dst, capacity, &used, "\n", 1);
        }
    } else if (s_current_len > 0) {
        if (timestamps) {
            char prefix[32];
            format_timestamp_prefix(prefix, sizeof(prefix), s_current_ts);
            append_to(dst, capacity, &used, prefix, strlen(prefix));
        }
        append_to(dst, capacity, &used, s_current, s_current_len);
        append_to(dst, capacity, &used, "\n", 1);
    }

    xSemaphoreGive(s_lock);
    return used;
}

/* 清空显示层状态；UART 驱动里已经收到的字节仍会在下一次 process 中显示。 */
void serial_monitor_clear(void)
{
    if (s_lock == NULL || xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) {
        return;
    }
    s_line_head = 0;
    s_line_count = 0;
    s_line_total = 0;
    s_current_len = 0;
    s_current[0] = '\0';
    s_hex_len = 0;
    s_hex_offset = 0;
    s_hex_line_start = 0;
    s_ansi = ANSI_NORMAL;
    s_utf8_need = 0;
    s_utf8_len = 0;
    s_last_cr = false;
    s_line_version++;
    xSemaphoreGive(s_lock);
}

/**
 * 切换 ASCII/HEX。两种模式的解析状态不兼容，因此切换时清空日志，
 * 并插入一条系统提示，避免把旧的文本行和新的 HEX 行混在一起。
 */
void serial_monitor_set_hex(bool enabled)
{
    if (s_hex_mode == enabled) {
        return;
    }
    if (s_lock == NULL || xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) {
        return;
    }
    if (s_hex_mode) {
        commit_hex_line();
    } else {
        commit_current();
    }
    s_hex_mode = enabled;
    s_ansi = ANSI_NORMAL;
    s_utf8_need = 0;
    s_utf8_len = 0;
    s_last_cr = false;
    s_current_len = 0;
    s_current[0] = '\0';
    s_hex_len = 0;
    s_hex_offset = 0;
    s_hex_line_start = 0;
    s_line_head = 0;
    s_line_count = 0;
    const char *mode_line = enabled ? "HEX DUMP MODE" : "TEXT MODE";
    add_line(mode_line, strlen(mode_line), now_ms(), LINE_SYSTEM);
    xSemaphoreGive(s_lock);
}

bool serial_monitor_is_hex(void)
{
    return s_hex_mode;
}

/**
 * 开启/关闭 UART 接收。
 *
 * 关闭时禁用 RX 中断、清空硬件 FIFO 和队列，避免关闭期间的数据在重新
 * 开启后突然涌入；StreamBuffer 里尚未解析的数据也一并复位。
 */
void serial_monitor_set_enabled(bool enabled)
{
    if (s_enabled == enabled) {
        return;
    }
    s_enabled = enabled;
    if (s_lock != NULL) {
        (void)xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    if (s_rx_stream != NULL) {
        xStreamBufferReset(s_rx_stream);
    }
    if (s_uart_queue != NULL) {
        xQueueReset(s_uart_queue);
    }
    uart_flush_input(MON_UART);
    if (enabled) {
        uart_enable_rx_intr(MON_UART);
    } else {
        uart_disable_rx_intr(MON_UART);
    }
    if (s_lock != NULL) {
        xSemaphoreGive(s_lock);
    }
}

bool serial_monitor_is_enabled(void)
{
    return s_enabled;
}

/* 冻结显示只是 UI 层状态；process() 仍会继续消费 UART 数据。 */
void serial_monitor_set_paused(bool paused)
{
    s_paused = paused;
}

bool serial_monitor_is_paused(void)
{
    return s_paused;
}

const char *serial_monitor_frame_name(serial_frame_t frame)
{
    switch (frame) {
    case SERIAL_FRAME_8N1: return "8N1";
    case SERIAL_FRAME_8E1: return "8E1";
    case SERIAL_FRAME_8O1: return "8O1";
    case SERIAL_FRAME_7E1: return "7E1";
    case SERIAL_FRAME_7O1: return "7O1";
    case SERIAL_FRAME_8N2: return "8N2";
    default: return "?";
    }
}

/* 把 UI 的帧格式枚举翻译成 ESP-IDF UART 参数。 */
static bool frame_settings(serial_frame_t frame, uart_word_length_t *data_bits,
                           uart_parity_t *parity, uart_stop_bits_t *stop_bits)
{
    switch (frame) {
    case SERIAL_FRAME_8N1:
        *data_bits = UART_DATA_8_BITS;
        *parity = UART_PARITY_DISABLE;
        *stop_bits = UART_STOP_BITS_1;
        return true;
    case SERIAL_FRAME_8E1:
        *data_bits = UART_DATA_8_BITS;
        *parity = UART_PARITY_EVEN;
        *stop_bits = UART_STOP_BITS_1;
        return true;
    case SERIAL_FRAME_8O1:
        *data_bits = UART_DATA_8_BITS;
        *parity = UART_PARITY_ODD;
        *stop_bits = UART_STOP_BITS_1;
        return true;
    case SERIAL_FRAME_7E1:
        *data_bits = UART_DATA_7_BITS;
        *parity = UART_PARITY_EVEN;
        *stop_bits = UART_STOP_BITS_1;
        return true;
    case SERIAL_FRAME_7O1:
        *data_bits = UART_DATA_7_BITS;
        *parity = UART_PARITY_ODD;
        *stop_bits = UART_STOP_BITS_1;
        return true;
    case SERIAL_FRAME_8N2:
        *data_bits = UART_DATA_8_BITS;
        *parity = UART_PARITY_DISABLE;
        *stop_bits = UART_STOP_BITS_2;
        return true;
    default:
        return false;
    }
}

/* 运行时修改波特率；失败时保持原设置。 */
bool serial_monitor_set_baud(uint32_t baud)
{
    if (baud < 300 || baud > 5000000) {
        return false;
    }
    if (uart_set_baudrate(MON_UART, baud) != ESP_OK) {
        ESP_LOGW(TAG, "could not set baud %lu", (unsigned long)baud);
        return false;
    }
    s_baud = baud;
    return true;
}

/* 运行时修改数据位/校验/停止位；只有三步都成功才更新 s_frame。 */
bool serial_monitor_set_frame(serial_frame_t frame)
{
    uart_word_length_t data_bits;
    uart_parity_t parity;
    uart_stop_bits_t stop_bits;
    if (!frame_settings(frame, &data_bits, &parity, &stop_bits)) {
        return false;
    }
    if (uart_set_word_length(MON_UART, data_bits) != ESP_OK ||
        uart_set_parity(MON_UART, parity) != ESP_OK ||
        uart_set_stop_bits(MON_UART, stop_bits) != ESP_OK) {
        ESP_LOGW(TAG, "could not apply frame %s", serial_monitor_frame_name(frame));
        return false;
    }
    s_frame = frame;
    return true;
}

/**
 * 发送数据到 UART1 TX。
 *
 * uart_write_bytes 在 TX 环形缓冲满时会阻塞，因此 UI 只允许发送短文本
 * （弹窗限制 240 字节）；这里循环处理部分写入，并累加发送计数。
 */
void serial_monitor_send(const void *data, size_t len)
{
    if (data == NULL || len == 0) {
        return;
    }
    size_t sent = 0;
    const uint8_t *p = (const uint8_t *)data;
    while (sent < len) {
        int n = uart_write_bytes(MON_UART, (const char *)(p + sent), len - sent);
        if (n <= 0) {
            break;
        }
        sent += (size_t)n;
    }
    if (sent > 0) {
        atomic_fetch_add(&s_tx_bytes, (unsigned)sent);
    }
}

/**
 * 追加系统消息（波特率/帧格式切换、启动信息等）。
 * 自动去掉结尾的 \r/\n，保证一条消息只占一行。
 */
void serial_monitor_log(const char *fmt, ...)
{
    char text[TERM_LINE_LEN];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    if (n <= 0) {
        return;
    }
    if ((size_t)n >= sizeof(text)) {
        n = (int)sizeof(text) - 1;
    }
    while (n > 0 && (text[n - 1] == '\n' || text[n - 1] == '\r')) {
        text[--n] = '\0';
    }
    if (s_lock == NULL || xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) {
        return;
    }
    add_line(text, (size_t)n, now_ms(), LINE_SYSTEM);
    xSemaphoreGive(s_lock);
}

/* 取出统计快照；原子计数保证 UART 任务和 UI 任务读取不撕裂。 */
serial_stats_t serial_monitor_get_stats(void)
{
    serial_stats_t stats = {
        .rx_bytes = atomic_load(&s_rx_bytes),
        .tx_bytes = atomic_load(&s_tx_bytes),
        .dropped_bytes = atomic_load(&s_dropped_bytes),
        .baud = s_baud,
        .frame = s_frame,
        .enabled = s_enabled,
        .hex_mode = s_hex_mode,
        .paused = s_paused,
    };
    return stats;
}

/* 用整数运算格式化 B/KB/MB，避免依赖 newlib 浮点 printf。 */
void serial_monitor_format_bytes(char *dst, size_t cap, uint32_t bytes)
{
    if (bytes < 1024) {
        snprintf(dst, cap, "%lu B", (unsigned long)bytes);
    } else if (bytes < 1024U * 1024U) {
        uint32_t whole = bytes / 1024U;
        uint32_t tenth = ((bytes % 1024U) * 10U) / 1024U;
        snprintf(dst, cap, "%lu.%lu KB", (unsigned long)whole, (unsigned long)tenth);
    } else {
        uint32_t whole = bytes / (1024U * 1024U);
        uint32_t tenth = ((bytes % (1024U * 1024U)) * 10U) / (1024U * 1024U);
        snprintf(dst, cap, "%lu.%lu MB", (unsigned long)whole, (unsigned long)tenth);
    }
}

/**
 * UART 接收任务：只做“搬运”，不解析。
 *
 * 事件队列负责通知 UART_DATA/溢出/校验错误等事件；DATA 时尽量把驱动
 * 环形缓冲里的数据读空，再写入 32 KB StreamBuffer。若 StreamBuffer 已满，
 * 多余字节计入 dropped_bytes。
 *
 * 优先级 12、绑核 0：高于 LVGL 任务，确保高波特率下及时排空硬件 FIFO。
 */
static void uart_rx_task(void *arg)
{
    (void)arg;
    uint8_t buf[256];

    while (true) {
        uart_event_t event;
        if (xQueueReceive(s_uart_queue, &event, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        if (!s_enabled) {
            continue;
        }

        switch (event.type) {
        case UART_DATA: {
            size_t available = 0;
            if (uart_get_buffered_data_len(MON_UART, &available) != ESP_OK) {
                break;
            }
            while (available > 0) {
                size_t want = available > sizeof(buf) ? sizeof(buf) : available;
                int n = uart_read_bytes(MON_UART, buf, want, 0);
                if (n <= 0) {
                    break;
                }
                size_t accepted = xStreamBufferSend(s_rx_stream, buf, (size_t)n, 0);
                if (accepted < (size_t)n) {
                    atomic_fetch_add(&s_dropped_bytes, (unsigned)((size_t)n - accepted));
                }
                atomic_fetch_add(&s_rx_bytes, (unsigned)n);
                available -= (size_t)n;
            }
            break;
        }
        case UART_FIFO_OVF:
        case UART_BUFFER_FULL:
            ESP_LOGW(TAG, "UART RX overflow, resetting input queue");
            uart_flush_input(MON_UART);
            xQueueReset(s_uart_queue);
            atomic_fetch_add(&s_dropped_bytes, (unsigned)event.size);
            break;
        case UART_PARITY_ERR:
            ESP_LOGW(TAG, "UART parity error");
            break;
        case UART_FRAME_ERR:
            ESP_LOGW(TAG, "UART frame error");
            break;
        default:
            break;
        }
    }
}

/**
 * 消费 StreamBuffer 并解析成终端行。
 *
 * 该函数只在 core0 的 serial_parse_task 中调用，不再占用 LVGL/UI 任务。
 * 每次最多处理 4 KB，处理完让出 CPU 给 UART 接收任务。
 */
bool serial_monitor_process(void)
{
    if (s_rx_stream == NULL || !s_enabled || s_lock == NULL) {
        return false;
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(20)) != pdTRUE) {
        return false;
    }

    uint8_t buf[512];
    size_t total = 0;
    bool changed = false;

    while (total < MON_PROCESS_MAX) {
        size_t n = xStreamBufferReceive(s_rx_stream, buf, sizeof(buf), 0);
        if (n == 0) {
            break;
        }
        for (size_t i = 0; i < n; ++i) {
            if (s_hex_mode) {
                hex_feed(buf[i]);
            } else {
                text_feed(buf[i]);
            }
        }
        total += n;
        changed = true;
    }
    /* 即使还没遇到换行，半行内容更新也要让 UI 刷新。 */
    if (changed) {
        s_line_version++;
    }
    xSemaphoreGive(s_lock);
    return changed;
}

/* core0 专用解析任务：UART 任务只搬运字节，这里负责 ANSI/UTF-8 解析。 */
static void serial_parse_task(void *arg)
{
    (void)arg;
    while (true) {
        bool changed = serial_monitor_process();
        vTaskDelay(pdMS_TO_TICKS(changed ? 1 : 10));
    }
}

uint32_t serial_monitor_get_line_version(void)
{
    return s_line_version;
}

/**
 * 初始化串口子系统。
 *
 * 顺序：
 *   1. 创建行缓冲互斥锁；
 *   2. 分配 80 行终端环形缓冲（优先 PSRAM）；
 *   3. 创建 32 KB StreamBuffer；
 *   4. 配置 UART1 参数和 GPIO53/54；
 *   5. 安装驱动（8 KB RX FIFO、4 KB TX 环形缓冲、24 项事件队列）；
 *   6. 启动 core0 的 UART 接收任务和解析任务。
 */
esp_err_t serial_monitor_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_lock != NULL, ESP_ERR_NO_MEM, TAG, "line mutex");

    s_lines = heap_caps_malloc(sizeof(term_line_t) * TERM_MAX_LINES,
                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_lines == NULL) {
        s_lines = heap_caps_malloc(sizeof(term_line_t) * TERM_MAX_LINES, MALLOC_CAP_8BIT);
    }
    ESP_RETURN_ON_FALSE(s_lines != NULL, ESP_ERR_NO_MEM, TAG, "terminal line buffer");
    memset(s_lines, 0, sizeof(term_line_t) * TERM_MAX_LINES);
    s_current_ts = now_ms();

    s_rx_stream = xStreamBufferCreate(MON_STREAM_SIZE, 1);
    ESP_RETURN_ON_FALSE(s_rx_stream != NULL, ESP_ERR_NO_MEM, TAG, "RX stream buffer");

    /* 默认 115200 8N1，无硬件流控；TX/RX 通过 GPIO matrix 映射到 53/54。 */
    uart_config_t uart_cfg = {
        .baud_rate = (int)s_baud,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .rx_flow_ctrl_thresh = 0,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_RETURN_ON_ERROR(uart_param_config(MON_UART, &uart_cfg), TAG, "UART config failed");
    ESP_RETURN_ON_ERROR(uart_set_pin(MON_UART, MON_TX_PIN, MON_RX_PIN,
                                     UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE),
                        TAG, "UART pin mapping failed");
    ESP_RETURN_ON_ERROR(uart_driver_install(MON_UART, MON_UART_RX_BUF, MON_UART_TX_BUF, 24, &s_uart_queue, 0),
                        TAG, "UART driver install failed");

    /* 8 字节触发一次 DATA 事件，2 个字符时间超时；低延迟且不会每字节中断。 */
    (void)uart_set_rx_full_threshold(MON_UART, 8);
    (void)uart_set_rx_timeout(MON_UART, 2);
    (void)uart_set_line_inverse(MON_UART, 0);

    /* 接收任务绑核 0，和绑核 1 的 LVGL/UI 任务分离，互不抢占渲染时间。 */
    BaseType_t ok = xTaskCreatePinnedToCore(uart_rx_task, "uart_rx", 4096, NULL, 12, &s_uart_task, 0);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "UART task");

    /* 解析也绑 core0，优先级低于 UART 搬运；LVGL 核不再做字节解析。 */
    ok = xTaskCreatePinnedToCore(serial_parse_task, "uart_parse", 6144, NULL, 6, &s_parse_task, 0);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "UART parse task");

    ESP_LOGI(TAG, "UART1 ready: RX=GPIO%d TX=GPIO%d %lu 8N1",
             MON_RX_PIN, MON_TX_PIN, (unsigned long)s_baud);
    return ESP_OK;
}
