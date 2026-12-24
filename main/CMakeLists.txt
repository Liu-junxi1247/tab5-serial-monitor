# 应用主组件：板级驱动 + 串口引擎 + LVGL 界面。
idf_component_register(
    SRCS
        "main.c"             # 入口、LVGL 任务
        "board_tab5.c"       # ST7123 显示/触摸、I2C 扩展器、背光
        "serial_monitor.c"   # UART1 接收/解析/发送
        "wifi_manager.c"     # ESP32-C6 Wi-Fi STA / NVS 凭据
        "time_service.c"     # RX8130 RTC + SNTP 校时
        "ui.c"               # LVGL 界面和交互
    INCLUDE_DIRS "."
    REQUIRES
        lvgl                 # 公开头文件 board_tab5.h/ui.h 会包含 lvgl.h
    PRIV_REQUIRES
        esp_lcd             # MIPI-DSI/DPI 面板
        esp_event           # Wi-Fi/IP 事件
        esp_netif           # STA netif
        esp_wifi            # Wi-Fi remote API
        lwip                # SNTP
        nvs_flash           # Wi-Fi 凭据
        esp_driver_gpio     # 触摸 INT 等 GPIO
        esp_driver_i2c      # 内部 I2C（PI4IO/触摸）
        esp_driver_ledc     # GPIO22 背光 PWM
        esp_driver_uart     # UART1
        esp_hw_support      # LDO 稳压器
        esp_timer           # LVGL tick/时间戳
        ui_font             # 项目自带的中文点阵字体
)
