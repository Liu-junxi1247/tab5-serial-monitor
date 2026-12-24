/**
 * @file board_tab5.c
 * @brief M5Stack Tab5（ESP32-P4NRW32）板级驱动。
 *
 * 硬件连接（依据 Tab5 原理图）：
 *   - 显示：ST7123，原生 720x1280，2-lane MIPI-DSI，1040 Mbps/lane，
 *           DPI 像素时钟 80 MHz，RGB565；
 *   - DSI PHY 电源：ESP32-P4 内部 LDO 通道 3，2.5 V；
 *   - 屏幕复位：PI4IOE5V6408 I2C 扩展器 0x43 的 bit4；
 *   - 触摸：ST7123 TDDI，I2C 0x55，SDA=GPIO31、SCL=GPIO32、INT=GPIO23，
 *           触摸复位为扩展器 0x43 的 bit5；
 *   - 背光：GPIO22，LEDC 通道 7，44.1 kHz PWM。
 *
 * ST7123 初始化表来自 LovyanGFX 的 Panel_ST7123 驱动（M5GFX/M5Unified
 * 在 Tab5 上使用的实现），这里改成 ESP-IDF esp_lcd 的 DBI/DPI API。
 */

#include "board_tab5.h"

#include <string.h>
#include <time.h>

#include "esp_attr.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_ldo_regulator.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/ledc.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "st7123_init.h"

static const char *TAG = "tab5";

/* Tab5 内部 I2C 总线（不是 PORT.A 的 53/54）。 */
#define TAB5_I2C_PORT          I2C_NUM_1
#define TAB5_I2C_SDA           GPIO_NUM_31
#define TAB5_I2C_SCL           GPIO_NUM_32
#define TAB5_TP_INT            GPIO_NUM_23
#define TAB5_LCD_BL            GPIO_NUM_22
#define TAB5_TOUCH_ADDR        0x55
#define TAB5_RTC_ADDR          0x32
#define TAB5_IO1_ADDR          0x43
#define TAB5_IO2_ADDR          0x44

/* ST7123 的原生分辨率；LVGL 逻辑分辨率在 board_tab5.h 中定义为 1280x720。 */
#define TAB5_LCD_H             BOARD_LCD_NATIVE_W
#define TAB5_LCD_V             BOARD_LCD_NATIVE_H
#define TAB5_LCD_BYTES         (TAB5_LCD_H * TAB5_LCD_V * 2)

/* 参考 M5Tab5 官方流畅示例：整屏缓冲放 PSRAM，一次渲染/旋转整屏，
 * 避免 40 行小缓冲导致一次滚动拆成几十次刷屏和软件旋转。 */
#define LVGL_BUF_PIXELS        (TAB5_LCD_H * TAB5_LCD_V)

/* I2C 设备句柄：两个 PI4IO 扩展器和 ST7123 触摸。 */
static i2c_master_bus_handle_t s_i2c_bus;
static i2c_master_dev_handle_t s_io1;
static i2c_master_dev_handle_t s_io2;
static i2c_master_dev_handle_t s_touch;
static i2c_master_dev_handle_t s_rtc;
static bool s_rtc_ready;

/* DSI/DPI 面板句柄和面板扫描输出的 framebuffer。 */
static esp_ldo_channel_handle_t s_dsi_ldo;
static esp_lcd_dsi_bus_handle_t s_dsi_bus;
static esp_lcd_panel_io_handle_t s_dbi_io;
static esp_lcd_panel_handle_t s_panel;
static void *s_framebuffer;
static bool s_display_ready;
static bool s_touch_ready;

/* DMA2D 把 LVGL 缓冲拷贝到 framebuffer 完成后，用这个信号量通知刷屏回调。 */
static SemaphoreHandle_t s_flush_done;

/* LVGL 显示、双绘制缓冲和触摸输入驱动。 */
static lv_disp_draw_buf_t s_draw_buf;
static lv_color_t *s_draw_buf1;
static lv_color_t *s_draw_buf2;
static lv_disp_drv_t s_disp_drv;
static lv_indev_drv_t s_indev_drv;
static esp_timer_handle_t s_lv_tick;
static bool s_lvgl_ready;
static uint8_t s_backlight_pct;

/* PI4IOE5V6408 使用 8 位寄存器地址；先写寄存器号，再写/读一个字节。 */
static esp_err_t io_write(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t value)
{
    uint8_t buf[2] = {reg, value};
    return i2c_master_transmit(dev, buf, sizeof(buf), 100);
}

static esp_err_t io_read(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t *value)
{
    return i2c_master_transmit_receive(dev, &reg, 1, value, 1, 100);
}

/* 依次执行 {寄存器, 值} 表；任何一步 NACK 都立即返回错误。 */
static esp_err_t io_write_seq(i2c_master_dev_handle_t dev, const uint8_t seq[][2], size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        ESP_RETURN_ON_ERROR(io_write(dev, seq[i][0], seq[i][1]), TAG, "expander write failed");
    }
    return ESP_OK;
}

/**
 * 初始化 Tab5 内部 I2C 总线，并挂载两个 PI4IOE5V6408。
 *
 * GPIO31/32 是板载内部 I2C（触摸、IO 扩展器、电源等共用），
 * 不要和 PORT.A 的 GPIO53/54 混淆。
 */
static esp_err_t board_i2c_init(void)
{
    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = TAB5_I2C_PORT,
        .sda_io_num = TAB5_I2C_SDA,
        .scl_io_num = TAB5_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .intr_priority = 0,
        .trans_queue_depth = 0,
        .flags.enable_internal_pullup = false,
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus_cfg, &s_i2c_bus), TAG, "I2C bus init failed");

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = TAB5_IO1_ADDR,
        .scl_speed_hz = 100000,
        .scl_wait_us = 0,
        .flags.disable_ack_check = false,
    };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(s_i2c_bus, &dev_cfg, &s_io1), TAG, "IO1 add failed");

    dev_cfg.device_address = TAB5_IO2_ADDR;
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(s_i2c_bus, &dev_cfg, &s_io2), TAG, "IO2 add failed");
    return ESP_OK;
}

/**
 * 配置 PI4IO1/PI4IO2，并产生屏幕和触摸的复位脉冲。
 *
 * 关键点：
 *   1. 先把 GPIO23（TP_INT）拉高，部分 Tab5 版本用它做触摸地址选择；
 *   2. PI4IO1 的 bit4 是 LCD_RST，bit5 是 TP_RST，低电平有效；
 *   3. 复位拉低 10 ms，再拉高并等待 120 ms，让 ST7123 完成上电初始化；
 *   4. 最后把 GPIO23 切回输入，避免影响触摸中断。
 */
static esp_err_t board_expander_init(void)
{
    /* TP_INT 在部分 Tab5 修订版上兼作触摸地址选择。 */
    gpio_config_t tp_int_cfg = {
        .pin_bit_mask = 1ULL << TAB5_TP_INT,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&tp_int_cfg), TAG, "TP_INT config failed");
    ESP_RETURN_ON_ERROR(gpio_set_level(TAB5_TP_INT, 1), TAG, "TP_INT set failed");

    uint8_t id = 0;
    ESP_RETURN_ON_ERROR(io_read(s_io1, 0x01, &id), TAG, "PI4IO1 not responding at 0x43");

    /* PI4IO1 复位拉低序列：bit4/bit5 输出低，其余按 M5GFX 的 Tab5 配置。 */
    static const uint8_t io1_reset_low[][2] = {
        {0x03, 0x7F}, /* 方向寄存器：bit0~6 输出，bit7 输入 */
        {0x05, 0x46}, /* 输出寄存器：LCD_RST(bit4)=0、TP_RST(bit5)=0 */
        {0x07, 0x00}, /* 输出高阻/驱动模式 */
        {0x0D, 0x7F}, /* 上拉选择 */
        {0x0B, 0x7F}, /* 上拉使能 */
    };
    /* PI4IO2 主要管理板级电源/使能，保留 M5GFX 的 Tab5 初始化值。 */
    static const uint8_t io2_cfg[][2] = {
        {0x03, 0xB9},
        {0x07, 0x06},
        {0x0D, 0xB9},
        {0x0B, 0xF9},
        {0x09, 0x40},
        {0x11, 0xBF},
        {0x05, 0x89},
    };
    /* 释放复位：bit4/bit5 同时拉高。 */
    static const uint8_t io1_reset_high[][2] = {
        {0x05, 0x76}, /* LCD_RST=1、TP_RST=1 */
    };

    ESP_RETURN_ON_ERROR(io_write_seq(s_io1, io1_reset_low, sizeof(io1_reset_low) / sizeof(io1_reset_low[0])),
                        TAG, "IO1 reset-low sequence failed");

    if (io_write_seq(s_io2, io2_cfg, sizeof(io2_cfg) / sizeof(io2_cfg[0])) != ESP_OK) {
        ESP_LOGW(TAG, "PI4IO2 not responding; continuing with IO1 only");
    }

    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_RETURN_ON_ERROR(io_write_seq(s_io1, io1_reset_high, sizeof(io1_reset_high) / sizeof(io1_reset_high[0])),
                        TAG, "IO1 reset-high sequence failed");
    vTaskDelay(pdMS_TO_TICKS(120));

    /* 释放 TP_INT：复位完成后切回输入，让触摸中断/地址选择回到正常状态。 */
    gpio_config_t tp_in_cfg = {
        .pin_bit_mask = 1ULL << TAB5_TP_INT,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&tp_in_cfg), TAG, "TP_INT input config failed");
    return ESP_OK;
}

/**
 * 初始化 GPIO22 背光 PWM。
 *
 * 使用 LEDC 低速模式、8 位分辨率、44.1 kHz；8 位在 44.1 kHz 下分频更容易
 * 配置，也不会产生可闻噪声。初始化时占空比为 0，屏幕保持黑屏直到 UI 画完。
 */
static esp_err_t board_backlight_init(void)
{
    ledc_timer_config_t timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_8_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = 44100,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_RETURN_ON_ERROR(ledc_timer_config(&timer), TAG, "backlight timer failed");

    ledc_channel_config_t channel = {
        .gpio_num = TAB5_LCD_BL,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_7,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = LEDC_TIMER_0,
        .duty = 0,
        .hpoint = 0,
    };
    ESP_RETURN_ON_ERROR(ledc_channel_config(&channel), TAG, "backlight channel failed");
    return ESP_OK;
}

/* 把 0~100 的亮度百分比换算成 8 位 LEDC 占空比。 */
void board_set_backlight(uint8_t percent)
{
    if (percent > 100) {
        percent = 100;
    }
    s_backlight_pct = percent;
    uint32_t duty = (255U * percent) / 100U;
    if (ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_7, duty) == ESP_OK) {
        ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_7);
    }
}

/**
 * 发送 ST7123 初始化命令表。
 *
 * 表的格式为：[总长度][命令][参数...]，总长度包含命令本身，0 表示结束。
 * 例如 {0x02, 0xA4, 0x31} 表示命令 0xA4 带一个参数 0x31。
 */
static esp_err_t st7123_send(const uint8_t *sequence)
{
    size_t i = 0;
    while (sequence[i] != 0) {
        uint8_t len = sequence[i];
        uint8_t cmd = sequence[i + 1];
        const uint8_t *params = (len > 1) ? &sequence[i + 2] : NULL;
        ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(s_dbi_io, cmd, params, len - 1),
                            TAG, "ST7123 command 0x%02X failed", cmd);
        i += len + 1;
    }
    return ESP_OK;
}

/**
 * DMA2D 完成“LVGL 缓冲 -> 面板 framebuffer”拷贝后的回调。
 *
 * 该回调可能运行在中断上下文，因此只做 GiveFromISR，不直接调用 LVGL。
 * 真正的 lv_disp_flush_ready() 在 disp_flush_cb() 里等待信号量后调用。
 */
static bool IRAM_ATTR on_color_trans_done(esp_lcd_panel_handle_t panel,
                                          esp_lcd_dpi_panel_event_data_t *edata,
                                          void *user_ctx)
{
    (void)panel;
    (void)edata;
    (void)user_ctx;
    BaseType_t high_task_woken = pdFALSE;
    if (s_flush_done) {
        xSemaphoreGiveFromISR(s_flush_done, &high_task_woken);
    }
    return high_task_woken == pdTRUE;
}

/**
 * 初始化 ST7123 的 DSI/DPI 显示链路。
 *
 * 顺序很重要：
 *   1. 打开 DSI PHY 的 2.5 V LDO；
 *   2. 创建 2-lane、1040 Mbps 的 DSI 总线；
 *   3. 创建 DBI 命令通道和 DPI 面板；
 *   4. 发送 ST7123 初始化表；
 *   5. 设置 MADCTL/COLMOD，启动 DPI 扫描；
 *   6. 清空 framebuffer，避免背光打开时看到随机数据。
 */
static esp_err_t board_display_init(void)
{
    /* VDD_MIPI_DPHY 由内部 LDO 通道 3 供电，固定 2.5 V。 */
    esp_ldo_channel_config_t ldo_cfg = {
        .chan_id = 3,
        .voltage_mv = 2500,
    };
    ESP_RETURN_ON_ERROR(esp_ldo_acquire_channel(&ldo_cfg, &s_dsi_ldo), TAG, "DSI PHY LDO failed");

    /* ST7123 在 Tab5 上使用 2 条数据 lane，每 lane 1040 Mbps。 */
    esp_lcd_dsi_bus_config_t bus_cfg = {
        .bus_id = 0,
        .num_data_lanes = 2,
        .phy_clk_src = MIPI_DSI_PHY_CLK_SRC_DEFAULT,
        .lane_bit_rate_mbps = 1040,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_dsi_bus(&bus_cfg, &s_dsi_bus), TAG, "DSI bus init failed");

    esp_lcd_dbi_io_config_t dbi_cfg = {
        .virtual_channel = 0,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_dbi(s_dsi_bus, &dbi_cfg, &s_dbi_io), TAG, "DBI IO init failed");

    /*
     * 720x1280 @ RGB565，DPI 80 MHz。
     * 这些前后肩参数来自 M5GFX 的 Tab5 适配，其中 VFP=220 尤其重要：
     * 缩短它会导致 ST7123 触摸停止工作。
     */
    esp_lcd_dpi_panel_config_t dpi_cfg = {
        .virtual_channel = 0,
        .dpi_clk_src = MIPI_DSI_DPI_CLK_SRC_DEFAULT,
        .dpi_clock_freq_mhz = 80,
        .pixel_format = LCD_COLOR_PIXEL_FORMAT_RGB565,
        .in_color_format = LCD_COLOR_FMT_RGB565,
        .out_color_format = LCD_COLOR_FMT_RGB565,
        .num_fbs = 1, /* 单 framebuffer，LVGL 局部刷新由 DMA2D 拷贝进去 */
        .video_timing = {
            .h_size = TAB5_LCD_H,
            .v_size = TAB5_LCD_V,
            .hsync_back_porch = 40,
            .hsync_pulse_width = 2,
            .hsync_front_porch = 40,
            .vsync_back_porch = 8,
            .vsync_pulse_width = 2,
            .vsync_front_porch = 220,
        },
        .flags.use_dma2d = true,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_dpi(s_dsi_bus, &dpi_cfg, &s_panel), TAG, "DPI panel init failed");

    esp_lcd_dpi_panel_event_callbacks_t callbacks = {
        .on_color_trans_done = on_color_trans_done,
        .on_refresh_done = NULL,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_dpi_panel_register_event_callbacks(s_panel, &callbacks, NULL),
                        TAG, "DPI callbacks failed");

    /* list0 是厂商初始化页；list1 负责 DISPON/SLPOUT 并需要 120 ms 等待。 */
    ESP_RETURN_ON_ERROR(st7123_send(st7123_init_list0), TAG, "ST7123 list0 failed");
    ESP_RETURN_ON_ERROR(st7123_send(st7123_init_list1), TAG, "ST7123 list1 failed");
    vTaskDelay(pdMS_TO_TICKS(120));

    /* MADCTL=0：RGB 顺序、不镜像；COLMOD=0x55：16-bit RGB565。 */
    uint8_t madctl = 0x00;
    uint8_t colmod = 0x55;
    ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(s_dbi_io, 0x36, &madctl, 1), TAG, "MADCTL failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(s_dbi_io, 0x3A, &colmod, 1), TAG, "COLMOD failed");

    /* 启动 DPI 视频扫描，然后取得驱动分配的 PSRAM framebuffer。 */
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(s_panel), TAG, "DPI start failed");
    ESP_RETURN_ON_ERROR(esp_lcd_dpi_panel_get_frame_buffer(s_panel, 1, &s_framebuffer),
                        TAG, "framebuffer get failed");
    ESP_RETURN_ON_FALSE(s_framebuffer != NULL, ESP_FAIL, TAG, "framebuffer is NULL");

    /* 先清成黑色。源和目标是同一块 framebuffer，draw_bitmap 只做 cache 回写。 */
    memset(s_framebuffer, 0, TAB5_LCD_BYTES);
    (void)esp_lcd_panel_draw_bitmap(s_panel, 0, 0, TAB5_LCD_H, TAB5_LCD_V, s_framebuffer);
    s_display_ready = true;
    ESP_LOGI(TAG, "ST7123 display ready: %dx%d, DSI 2-lane 1040 Mbps", TAB5_LCD_H, TAB5_LCD_V);
    return ESP_OK;
}

/**
 * 读写 ST7123 触摸寄存器。
 *
 * 注意 ST7123 触摸使用 16 位寄存器地址（先高字节后低字节），
 * 这和 PI4IO 扩展器的 8 位寄存器地址不同。
 */
static esp_err_t touch_transfer(uint16_t reg, uint8_t *data, size_t len)
{
    if (s_touch == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t addr[2] = {(uint8_t)(reg >> 8), (uint8_t)(reg & 0xFF)};
    /* 触摸读取在 LVGL 任务里同步执行；超时过长会让整屏 UI 卡住。 */
    return i2c_master_transmit_receive(s_touch, addr, sizeof(addr), data, len, 20);
}

/**
 * 初始化 ST7123 触摸。
 *
 * 触摸和显示共用一颗 ST7123（TDDI），但触摸是独立的 I2C 从机：
 * 地址 0x55、400 kHz、16 位寄存器。上电复位后最多重试 6 次读取固件版本，
 * 读不到只记录警告，不阻塞屏幕显示。
 */
static esp_err_t board_touch_init(void)
{
    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = TAB5_TOUCH_ADDR,
        .scl_speed_hz = 400000,
        .scl_wait_us = 0,
        .flags.disable_ack_check = false,
    };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(s_i2c_bus, &dev_cfg, &s_touch), TAG, "touch add failed");

    uint8_t fw = 0;
    for (int attempt = 0; attempt < 6; ++attempt) {
        /* 0x0000 是触摸固件版本寄存器，用来确认从机已经退出复位。 */
        if (touch_transfer(0x0000, &fw, 1) == ESP_OK) {
            s_touch_ready = true;
            ESP_LOGI(TAG, "ST7123 touch ready, firmware 0x%02X", fw);
            return ESP_OK;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }

    ESP_LOGW(TAG, "ST7123 touch did not answer at 0x%02X", TAB5_TOUCH_ADDR);
    return ESP_OK;
}

/* RX8130 的 8 位寄存器读写；寄存器数据格式为 BCD。 */
static esp_err_t rtc_read_regs(uint8_t reg, uint8_t *data, size_t len)
{
    if (s_rtc == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    return i2c_master_transmit_receive(s_rtc, &reg, 1, data, len, 50);
}

static esp_err_t rtc_write_regs(uint8_t reg, const uint8_t *data, size_t len)
{
    if (s_rtc == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t buf[9];
    if (len > sizeof(buf) - 1) {
        return ESP_ERR_INVALID_SIZE;
    }
    buf[0] = reg;
    memcpy(&buf[1], data, len);
    return i2c_master_transmit(s_rtc, buf, len + 1, 50);
}

static uint8_t rtc_bcd2bin(uint8_t v)
{
    return (uint8_t)(((v >> 4) * 10U) + (v & 0x0FU));
}

static uint8_t rtc_bin2bcd(uint8_t v)
{
    return (uint8_t)(((v / 10U) << 4) | (v % 10U));
}

esp_err_t board_rtc_init(void)
{
    if (s_rtc_ready) {
        return ESP_OK;
    }
    i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = TAB5_RTC_ADDR,
        .scl_speed_hz = 400000,
        .scl_wait_us = 0,
        .flags.disable_ack_check = false,
    };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(s_i2c_bus, &cfg, &s_rtc), TAG, "RTC add failed");

    uint8_t flags = 0;
    uint8_t volt = 0;
    if (rtc_read_regs(0x1F, &flags, 1) != ESP_OK || rtc_read_regs(0x1D, &volt, 1) != ESP_OK) {
        return ESP_FAIL;
    }
    uint8_t clear = flags | 0x30;
    (void)rtc_write_regs(0x1F, &clear, 1);
    uint8_t zero = 0;
    (void)rtc_write_regs(0x30, &zero, 1);
    (void)rtc_write_regs(0x1E, &zero, 1);

    s_rtc_ready = true;
    struct tm rtc_now;
    if (board_rtc_read(&rtc_now)) {
        ESP_LOGI(TAG, "RX8130 RTC ready at 0x%02X, time %04d-%02d-%02d %02d:%02d:%02d (flags %02X/%02X)",
                 TAB5_RTC_ADDR, rtc_now.tm_year + 1900, rtc_now.tm_mon + 1, rtc_now.tm_mday,
                 rtc_now.tm_hour, rtc_now.tm_min, rtc_now.tm_sec, flags, volt);
    } else {
        ESP_LOGI(TAG, "RX8130 RTC ready at 0x%02X, time registers invalid (flags %02X/%02X)",
                 TAB5_RTC_ADDR, flags, volt);
    }
    return ESP_OK;
}

bool board_rtc_read(struct tm *utc)
{
    /* 显示时间优先直接使用 RTC 寄存器；VLF/VBLF 只用于提示电池状态，
     * 不能阻止已经可解码的时间显示（否则每次上电都是 "--"）。 */
    if (utc == NULL || !s_rtc_ready) {
        return false;
    }
    uint8_t b[7];
    if (rtc_read_regs(0x10, b, sizeof(b)) != ESP_OK) {
        return false;
    }
    uint8_t sec = rtc_bcd2bin(b[0] & 0x7F);
    uint8_t min = rtc_bcd2bin(b[1] & 0x7F);
    uint8_t hour = rtc_bcd2bin(b[2] & 0x3F);
    uint8_t wday_mask = b[3] & 0x7F;
    uint8_t day = rtc_bcd2bin(b[4] & 0x3F);
    uint8_t month = rtc_bcd2bin(b[5] & 0x1F);
    uint16_t year = (uint16_t)(2000 + rtc_bcd2bin(b[6]));

    if (sec > 59 || min > 59 || hour > 23 || day < 1 || day > 31 ||
        month < 1 || month > 12 || year < 2020 || year > 2099 || wday_mask == 0) {
        return false;
    }
    memset(utc, 0, sizeof(*utc));
    utc->tm_sec = sec;
    utc->tm_min = min;
    utc->tm_hour = hour;
    utc->tm_mday = day;
    utc->tm_mon = month - 1;
    utc->tm_year = year - 1900;
    utc->tm_wday = __builtin_ctz(wday_mask);
    utc->tm_isdst = 0;
    return true;
}

esp_err_t board_rtc_write(const struct tm *utc)
{
    if (utc == NULL || !s_rtc_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    int year = utc->tm_year + 1900;
    if (year < 2000 || year > 2099) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t b[7] = {
        rtc_bin2bcd((uint8_t)utc->tm_sec),
        rtc_bin2bcd((uint8_t)utc->tm_min),
        rtc_bin2bcd((uint8_t)utc->tm_hour),
        (uint8_t)(1U << ((utc->tm_wday < 0 || utc->tm_wday > 6) ? 0 : utc->tm_wday)),
        rtc_bin2bcd((uint8_t)utc->tm_mday),
        rtc_bin2bcd((uint8_t)(utc->tm_mon + 1)),
        rtc_bin2bcd((uint8_t)(year % 100)),
    };
    esp_err_t err = rtc_write_regs(0x10, b, sizeof(b));
    if (err != ESP_OK) {
        return err;
    }
    uint8_t flags = 0;
    if (rtc_read_regs(0x1F, &flags, 1) == ESP_OK) {
        flags |= 0x30;
        (void)rtc_write_regs(0x1F, &flags, 1);
    }
    return ESP_OK;
}

/**
 * 一次性完成所有板级硬件初始化。
 *
 * 顺序：I2C -> IO 扩展器/复位 -> 背光 PWM(0%) -> DSI 屏幕 -> 触摸 -> RTC。
 * 背光必须保持关闭到 LVGL 画出第一帧，否则会看到 PSRAM 中的随机花屏。
 */
esp_err_t board_init(void)
{
    s_flush_done = xSemaphoreCreateBinary();
    ESP_RETURN_ON_FALSE(s_flush_done != NULL, ESP_ERR_NO_MEM, TAG, "flush semaphore");

    ESP_RETURN_ON_ERROR(board_i2c_init(), TAG, "I2C init failed");
    ESP_RETURN_ON_ERROR(board_expander_init(), TAG, "expander/reset init failed");
    ESP_RETURN_ON_ERROR(board_backlight_init(), TAG, "backlight init failed");
    board_set_backlight(0);

    ESP_RETURN_ON_ERROR(board_display_init(), TAG, "display init failed");
    ESP_RETURN_ON_ERROR(board_touch_init(), TAG, "touch init failed");
    if (board_rtc_init() != ESP_OK) {
        ESP_LOGW(TAG, "RX8130 RTC not available");
    }
    return ESP_OK;
}

/* 触摸探测结果；false 时 UI 仍可显示，但底栏会提示 NO TOUCH。 */
bool board_touch_present(void)
{
    return s_touch_ready;
}

/* 轮询触摸寄存器前先判断触摸是否初始化成功，避免无意义的 I2C 超时。 */
static esp_err_t touch_read_reg(uint16_t reg, uint8_t *data, size_t len)
{
    if (!s_touch_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    return touch_transfer(reg, data, len);
}

/**
 * LVGL 触摸读取回调，由 LVGL 每 20 ms 左右调用一次。
 *
 * ST7123 触摸寄存器：
 *   0x0010 bit3 = with_coord，表示当前有坐标上报；
 *   0x0009      = 当前触摸点数；
 *   0x0014      = 8 字节/点的触摸报告。
 *
 * 每个点第 0 字节：bit0~5 是 X 高 6 位，bit7 是 valid。
 * 这里只取第一个有效点；坐标是面板原生的 0~719 / 0~1279，
 * 旋转由 LVGL 的 display rotation 统一处理，驱动里不再 swap/mirror。
 */
static void touch_read_cb(lv_indev_drv_t *drv, lv_indev_data_t *data)
{
    (void)drv;

    /* 松开时 LVGL 需要知道最后位置，否则某些点击判定会跳变。 */
    static lv_point_t last_point;
    uint8_t adv = 0;
    if (touch_read_reg(0x0010, &adv, 1) != ESP_OK || (adv & 0x08) == 0) {
        data->state = LV_INDEV_STATE_RELEASED;
        data->point = last_point;
        return;
    }

    uint8_t touches = 0;
    if (touch_read_reg(0x0009, &touches, 1) != ESP_OK) {
        data->state = LV_INDEV_STATE_RELEASED;
        data->point = last_point;
        return;
    }
    /* 0 个触摸点就是松手；不能强行改成 1，否则会拿旧坐标继续上报 PRESSED，
     * 导致依赖“松开”事件的按钮（发送、返回、ABC）永远不触发。 */
    if (touches == 0) {
        data->state = LV_INDEV_STATE_RELEASED;
        data->point = last_point;
        return;
    }
    if (touches > 10) {
        touches = 10;
    }

    uint8_t report[80] = {0};
    if (touch_read_reg(0x0014, report, touches * 8U) != ESP_OK) {
        data->state = LV_INDEV_STATE_RELEASED;
        data->point = last_point;
        return;
    }

    for (uint8_t i = 0; i < touches; ++i) {
        const uint8_t *p = &report[i * 8];
        if ((p[0] & 0x80) == 0) {
            continue;
        }
        uint16_t x = ((uint16_t)(p[0] & 0x3F) << 8) | p[1];
        uint16_t y = ((uint16_t)p[2] << 8) | p[3];
        if (x >= TAB5_LCD_H) {
            x = TAB5_LCD_H - 1;
        }
        if (y >= TAB5_LCD_V) {
            y = TAB5_LCD_V - 1;
        }
        last_point.x = x;
        last_point.y = y;
        data->point = last_point;
        data->state = LV_INDEV_STATE_PRESSED;
        return;
    }

    data->state = LV_INDEV_STATE_RELEASED;
    data->point = last_point;
}

/**
 * LVGL 刷屏回调。
 *
 * 由于开启了软件旋转（sw_rotate=1），LVGL 传进来的 area/color_p 已经是
 * 面板原生 720x1280 方向的一块矩形。这里用 DMA2D 把它拷进 DPI framebuffer，
 * 等 on_color_trans_done 给出信号量后再告诉 LVGL “这块刷完了”。
 */
static void disp_flush_cb(lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *color_p)
{
    if (!s_display_ready) {
        lv_disp_flush_ready(drv);
        return;
    }

    /* 丢弃初始化清屏时留下的完成信号，避免误判本次 DMA 已完成。 */
    (void)xSemaphoreTake(s_flush_done, 0);

    esp_err_t err = esp_lcd_panel_draw_bitmap(s_panel,
                                              area->x1,
                                              area->y1,
                                              area->x2 + 1,
                                              area->y2 + 1,
                                              color_p);
    if (err == ESP_OK) {
        if (xSemaphoreTake(s_flush_done, pdMS_TO_TICKS(150)) != pdTRUE) {
            ESP_LOGW(TAG, "display flush timeout at (%d,%d)-(%d,%d)",
                     area->x1, area->y1, area->x2, area->y2);
        }
    } else {
        ESP_LOGW(TAG, "display flush failed: %s", esp_err_to_name(err));
    }
    lv_disp_flush_ready(drv);
}

/* 整屏缓冲约 1.84 MB，必须放 PSRAM；内部 SRAM 放不下。 */
static lv_color_t *alloc_draw_buffer(void)
{
    size_t bytes = LVGL_BUF_PIXELS * sizeof(lv_color_t);
    lv_color_t *p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == NULL) {
        p = heap_caps_malloc(bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
    }
    return p;
}

/* LVGL 的 1 ms 心跳，由 esp_timer 周期回调提供。 */
static void lv_tick_cb(void *arg)
{
    (void)arg;
    lv_tick_inc(1);
}

/**
 * 初始化 LVGL 并注册显示/触摸。
 *
 * 关键配置：
 *   - 整屏 PSRAM 绘制缓冲，和官方 M5Tab5 示例一致；滚动时避免小块渲染/旋转；
 *   - sw_rotate=1，用软件旋转把 1280x720 的 UI 映射到 720x1280 面板；
 *   - 注册触摸为 LV_INDEV_TYPE_POINTER；
 *   - 1 ms tick 让 LVGL 动画/定时器正常工作。
 */
esp_err_t board_lvgl_init(void)
{
    ESP_RETURN_ON_FALSE(!s_lvgl_ready, ESP_ERR_INVALID_STATE, TAG, "LVGL already initialized");
    ESP_RETURN_ON_FALSE(s_display_ready, ESP_ERR_INVALID_STATE, TAG, "display not ready");

    lv_init();

    s_draw_buf1 = alloc_draw_buffer();
    s_draw_buf2 = NULL;
    ESP_RETURN_ON_FALSE(s_draw_buf1, ESP_ERR_NO_MEM, TAG, "LVGL full draw buffer");
    lv_disp_draw_buf_init(&s_draw_buf, s_draw_buf1, NULL, LVGL_BUF_PIXELS);

    lv_disp_drv_init(&s_disp_drv);
    /* 这里填的是面板原生分辨率；旋转后 LVGL 逻辑分辨率会变为 1280x720。 */
    s_disp_drv.hor_res = TAB5_LCD_H;
    s_disp_drv.ver_res = TAB5_LCD_V;
    s_disp_drv.flush_cb = disp_flush_cb;
    s_disp_drv.draw_buf = &s_draw_buf;
    s_disp_drv.sw_rotate = 1;   /* 必须为 1，否则 ROT_90 不生效 */
    s_disp_drv.full_refresh = 0;/* 局部刷新，减少 DMA/CPU 开销 */
    s_disp_drv.direct_mode = 0;
    s_disp_drv.antialiasing = 1;

    lv_disp_t *disp = lv_disp_drv_register(&s_disp_drv);
    ESP_RETURN_ON_FALSE(disp != NULL, ESP_FAIL, TAG, "LVGL display registration");

    /* 横屏使用：把原生竖屏顺时针旋转 90°，触摸坐标由 LVGL 同步旋转。 */
    lv_disp_set_rotation(disp, LV_DISP_ROT_90);

    lv_indev_drv_init(&s_indev_drv);
    s_indev_drv.type = LV_INDEV_TYPE_POINTER;
    s_indev_drv.read_cb = touch_read_cb;
    /* 设置页切换依赖手势：40 px 位移、最小速度 3，既不易误触也足够灵敏。 */
    s_indev_drv.gesture_limit = 40;
    s_indev_drv.gesture_min_velocity = 3;
    /* 松开即停，不做惯性甩动；否则重绘慢时会表现为“松手后继续滚”。 */
    s_indev_drv.scroll_throw = 0;
    lv_indev_t *indev = lv_indev_drv_register(&s_indev_drv);
    ESP_RETURN_ON_FALSE(indev != NULL, ESP_FAIL, TAG, "LVGL touch registration");

    esp_timer_create_args_t tick_args = {
        .callback = lv_tick_cb,
        .arg = NULL,
        .name = "lv_tick",
    };
    ESP_RETURN_ON_ERROR(esp_timer_create(&tick_args, &s_lv_tick), TAG, "LVGL tick timer create");
    ESP_RETURN_ON_ERROR(esp_timer_start_periodic(s_lv_tick, 1000), TAG, "LVGL tick timer start");

    s_lvgl_ready = true;
    ESP_LOGI(TAG, "LVGL ready: %dx%d, rotated 90 deg, backlight %u%%",
             BOARD_LCD_H_RES, BOARD_LCD_V_RES, s_backlight_pct);
    return ESP_OK;
}
