# TAB5 便携串口监视器 / Tab5 Serial Monitor

## 界面预览

| 串口监视器 | 设置 |
| --- | --- |
| ![串口监视器界面](docs/screenshots/monitor.png) | ![设置界面](docs/screenshots/settings.png) |

> 两张图都是真机 LVGL 画面渲染结果。监视器中的日志为示例数据；设置页的 WiFi 名称已脱敏为 `ExampleWiFi`。

## 中文简介

基于 **M5Stack Tab5（ESP32-P4NRW32）** 的便携串口监视器固件。屏幕使用板载 **ST7123** 5 英寸 MIPI-DSI 面板，界面使用 **LVGL 8.4** 和中文点阵字体。串口终端内置常用中文字库，支持 UTF-8 中文日志显示；设备界面本身也使用中文。

串口固定映射为：

| 信号 | ESP32-P4 GPIO |
| --- | --- |
| UART1 RX | **GPIO53** |
| UART1 TX | **GPIO54** |
| GND | GND |

> **只接 3.3 V TTL 电平。** 不要直接连接 RS-232（±12 V）或 5 V 串口；否则会损坏 ESP32-P4。GPIO53/54 同时是 I²C 信号，板上有上拉电阻，用作 UART 没有问题，但不要再把这两个引脚当 I²C 使用。

## English Overview

**Tab5 Serial Monitor** is an open-source serial monitor firmware for the **M5Stack Tab5 (ESP32-P4NRW32)**. It provides a 1280×720 LVGL terminal with a dark theme, UART1 on GPIO53/GPIO54, baud rates from 9600 bps to 2 Mbps, ASCII and HEX display modes, timestamps, selectable terminal font sizes (16/20/24 px), ESP-IDF-style log-level coloring, adjustable backlight brightness, RX8130 RTC/SNTP timekeeping, and optional Wi-Fi configuration with credentials stored in NVS.

The terminal's built-in CJK font supports UTF-8 and **Chinese text** out of the box; the on-device UI is also in Chinese. The project code is licensed under GPL-3.0. See the sections below for hardware details, build steps, and the ESP-Hosted power-sequence patch.

## 功能

- 开机直接进入 **1280×720 全屏监视器**，不再显示侧栏。
- **从左向右滑动**进入设置页；设置页不响应滑动退出，只能点左上角 `返回` 回到监视器，避免拖亮度滑块、下拉框等控件时误触翻页；屏幕顶部保留悬浮“设置”按钮。
- `监视器操作 -> 顶部悬浮` 默认打开；关闭后变成**纯终端画面**，清空仍在该卡片里。
- 顶部悬浮栏提供 `串口已开启/串口已关闭`、`清空`、`发送`，不占用终端布局。
- 1280×720 横屏 LVGL 界面，深色终端风格，中文菜单/按钮/状态提示。
- UART1：GPIO53 RX / GPIO54 TX，默认 115200 8N1。
- 波特率：9600、19200、38400、57600、115200、230400、460800、921600、1500000、2000000。
- 帧格式：8N1、8E1、8O1、7E1、7O1、8N2。
- ASCII 终端模式：自动去除 ANSI/CSI/OSC 转义序列，支持 CR、LF、CRLF、退格和 Tab。
- HEX Dump 模式：16 字节一行，带偏移和 ASCII 区。
- 时间戳、自动滚动、清屏；时间戳来自 RX8130 RTC / SNTP 网络时间（北京时间 UTC+8），串口日志时间戳格式为 `[HH:MM:SS]`。设置页时间栏每次刷新直接读取 RX8130，显示完整 `YYYY-MM-DD HH:MM:SS`，不带 `未同步` 字样。
- 设置页 `终端显示` 区域可选择终端字号 `16/20/24 px` 和颜色 `ESP-IDF 样式 / 白色`。ESP-IDF 样式按日志级别给整行着色：`E` 红、`W` 黄、`I` 绿、`D` 蓝、`V` 紫，其他文本白色；白色模式全部使用纯白。HEX 模式固定使用 16 px 等宽字体。
- 设置页 `视图` 区域新增屏幕亮度滑块（1%~100%，默认 80%），拖动时立即调整背光，右侧显示当前百分比。
- 设置页右下角有独立的 `WiFi` 区域，包含开关、状态文字和 `配置` 按钮；关闭时直接显示 Flash 中已保存的 SSID（如 `已保存 MyWiFi`，不再加 `状态:` 前缀）；每次开机默认关闭，打开后优先用已保存的 SSID/密码自动连接，不会自动弹出配置页。配网页点 `取消` 或连接失败时，开关会自动拨回关闭。SSID/密码保存在 NVS（Flash），不会在开机时自动联网。
- 点 `发送` 进入发送模式：顶部露出串口监视器，键盘面板顶部内嵌 `1240×42` 的单行输入框，下半屏为全宽键盘，发送按钮在键盘右下角；发送后键盘保持展开，点顶部监视器区域才退出。
- 串口文本固定按 **UTF-8** 解析，终端内置常用中文字库，可直接显示 UTF-8 中文日志。
- RX/TX 字节统计、丢弃字节统计。
- 最近 80 行滚动历史；输入缓冲区 32 KB。

## 硬件参考

原理图 PDF 中的显示/触摸相关连接：

- **显示**：ST7123，720×1280 原生竖屏，2-lane MIPI-DSI，1040 Mbps/lane，DPI 80 MHz；VDD_MIPI_DPHY 由内部 LDO 通道 3 提供 2.5 V。
- **显示复位**：PI4IOE5V6408 I/O 扩展器（I²C 0x43）的 bit4，不是普通 GPIO。
- **背光**：GPIO22，LEDC PWM，44.1 kHz。
- **触摸**：ST7123 的 TDDI 触摸，I²C 0x55，SDA=GPIO31、SCL=GPIO32、INT=GPIO23；触摸复位由 I/O 扩展器的 bit5 控制。
- **串口**：GPIO53/54。
- **RTC**：RX8130，I²C 0x32（与触摸共用 GPIO31/32 总线），内部保存 UTC。
- **Wi‑Fi**：板载 ESP32-C6 协处理器，通过 ESP-Hosted SDIO Slot 1 连接（CLK 12、CMD 13、D0 11、D1 10、D2 9、D3 8、复位 15）。

固件中的 ST7123 初始化表来自 LovyanGFX 的 `Panel_ST7123` 驱动（M5Stack 在 M5GFX/M5Unified 中使用的实现），并按 ESP-IDF 的 `esp_lcd` MIPI-DSI API 重写。

## 构建

要求 **ESP-IDF 5.5.x**，目标 `esp32p4`。项目已经包含 `sdkconfig.defaults`，会配置：

- 16 MB flash、8 MB 应用分区、7 MB SPIFFS 存储分区
- 32 MB PSRAM，200 MHz，HEX 模式
- 360 MHz CPU、FreeRTOS 1000 Hz
- ESP-Hosted + esp_wifi_remote（Tab5 C6，SDIO 10 MHz，Wi‑Fi 缓冲放 PSRAM，L2 cache line 64 B）
- 本机 Tab5 v1.3 实测 C6 复位为 **active-high**；ESP-Hosted 的原 constructor 已禁用，改为在板级上电完成后由 `time_service_init_network()` 显式调用 `esp_hosted_init()`。补丁保存在 `patches/esp_hosted_2.12.12_disable_constructor.patch`，重新下载 `managed_components` 后需要重新应用。

ESP-IDF 5.5.2 自带的组件管理器 2.4.6 无法解析 ESP-Hosted 新依赖的 `== 1` 规则，需先升级到 `idf-component-manager>=2.5.3`。

```powershell
# 在 ESP-IDF 环境中
idf.py -B build-p4 set-target esp32p4
idf.py -B build-p4 reconfigure
# 下载 managed_components 后应用 Tab5 的 C6 上电时序补丁
git apply patches/esp_hosted_2.12.12_disable_constructor.patch
idf.py -B build-p4 build
```

> `espressif__esp_hosted` 重新下载或被覆盖后，需要再次执行 `git apply`。C6 协处理器还需要与 ESP-Hosted 2.12.12 兼容的 C6 固件；仓库不包含 C6 固件，若启动日志出现 Host/C6 版本不匹配，请先升级 C6。

如果已有旧的 `sdkconfig`，先删除它，让 `sdkconfig.defaults` 生效：

```powershell
Remove-Item sdkconfig
idf.py -B build-p4 build
```

> 工作区里如果还留着早期 `build/` 目录，可以直接忽略；本项目的构建目录是 `build-p4/`，VS Code/clangd 配置也已指向它。全新克隆时用 `build/` 也可以。

烧录（把 COMx 换成实际串口）：

```powershell
idf.py -B build-p4 -p COMx flash
idf.py -B build-p4 -p COMx monitor
```

也可以直接使用 `firmware/tab5_serial_monitor_full.bin`（从 0x0 烧录）。**直接烧全量镜像会覆盖 NVS 分区，清掉已保存的 Wi‑Fi 凭据**；要保留凭据请使用 `firmware/flash.ps1`，它会先备份 NVS、烧录全量镜像、再恢复 NVS：

```powershell
.\firmware\flash.ps1 -Port COMx
```

`idf.py flash` 按 bootloader/分区表/app 分地址烧录，不会碰 NVS；只更新应用也可以烧 `tab5_serial_monitor.bin` 到 `0x10000`。

应用日志默认走 UART0（GPIO37/38），同时启用了 USB Serial/JTAG 作为第二控制台。业务串口是独立的 **UART1**，不会与日志控制台冲突。

## 使用

1. 将外部设备的 **TX** 接到 Tab5 的 **GPIO53（RX）**，外部设备的 **RX** 接到 **GPIO54（TX）**，并连接公共 GND。
2. 开机默认显示全屏监视器；**从左向右滑动**进入设置页。
3. 在 `连接` 卡片选择波特率和帧格式（立即生效）。
4. 数据会显示在全屏接收区；`视图` 可打开时间戳、自动滚动或十六进制。
4.1. 在设置页右下角 `WiFi` 区域打开开关：会先用 Flash 中保存的凭据自动连接；需要配置或更换网络时点旁边的 `配置` 按钮，用屏幕键盘输入 2.4 GHz Wi‑Fi 名称和密码（密码右侧有 `显示密码/隐藏密码` 按钮）并点 `连接`。每次开机开关默认关闭，重新打开就会尝试之前保存的网络。联网后 SNTP（`pool.ntp.org`）校准系统时间并写入 RX8130；串口时间戳显示为本地时间 `[HH:MM:SS]`，设置页显示完整日期时间。
5. 想要完全无按钮的纯终端，关闭 `监视器操作 -> 顶部悬浮`；恢复显示则重新打开。
6. 点顶部悬浮栏 `发送`，下半屏键盘展开，顶部仍露出监视器；在单行文本框输入内容后点键盘右下角 `发送`。发送后键盘不会收起，可继续输入；点顶部监视器区域才退出发送模式。
7. 发送内容的行尾（默认 LF，可选无/LF/CR/CRLF）在设置页 `监视器操作` 里选择；S3 端若用 `readStringUntil('\n')` 解析命令，必须保留 LF。
8. 顶部 `串口已开启` 可点击关闭接收，按钮变为 `串口已关闭`；再次点击重新开启。
9. `清空` 清空当前显示。
10. 设置页点左上角 `返回` 回到监视器。

### UART 管脚注意事项

- GPIO53/54 不是 5 V 容忍引脚，外部电平必须为 3.3 V。
- 如果外部设备是 RS-232 或 RS-485，请先加合适的电平转换/收发器，不能直接接入。
- 默认无硬件流控（RTS/CTS）；高波特率长距离连接建议降低波特率或增加隔离/驱动。
- 串口文本固定按 **UTF-8** 解析；非 UTF-8 数据会显示为 `?`，这类数据可切 **HEX dump** 查看。
- 文本模式内置常用中文字库，UTF-8 中文日志可直接显示。

## 代码结构

关键硬件时序、并发模型、环形缓冲、ANSI 状态机和 UI 布局均在源码中带有中文注释。

并发模型：UART 搬运和 ANSI/UTF-8 解析都绑在 **core0**，LVGL 渲染、触摸和发送页绑在 **core1**；行缓冲用互斥锁保护，UI 只读取快照和行版本号，不再参与字节解析。

显示性能：LVGL 使用 **整屏 PSRAM 绘制缓冲**（与 M5Tab5 官方流畅示例一致），终端改为 **每行独立 label + 增量创建**，不再反复重排整段大文本；触摸滚动关闭松手惯性，手动翻看历史时暂停自动跟随，滑回底部后恢复。LVGL 刷新周期 16 ms（60 Hz 目标），触摸采样周期提高到 10 ms。

| 文件 | 作用 |
| --- | --- |
| `main/board_tab5.c/.h` | I²C 扩展器、ST7123 DSI 面板、触摸、背光、LVGL 显示/触摸驱动 |
| `main/st7123_init.h` | ST7123 DSI 初始化命令表 |
| `main/serial_monitor.c/.h` | UART1 驱动、32 KB 接收环形流、ANSI 解析、行缓冲、HEX dump |
| `main/ui.c/.h` | 中文 LVGL 界面、全屏发送页、统计与状态更新 |
| `components/ui_font/` | Noto Sans SC 界面字库 + 完整常用中文终端字库 |
| `tools/gen_ui_font.py` | 中文点阵字体生成脚本（已生成 `ui_font.c`，正常构建不需要运行） |
| `main/main.c` | 初始化顺序和 LVGL 任务 |
| `components/lvgl/` | LVGL 8.4.0 源码与 `lv_conf.h` |
| `partitions.csv` | 16 MB flash 分区表 |
| `sdkconfig.defaults` | Tab5/ESP32-P4 默认配置 |

## 显示/触摸适配说明

- 面板按原生 720×1280 初始化，LVGL 用 `LV_DISP_ROT_90` 旋转为 1280×720；触摸坐标交给 LVGL 的旋转层处理，因此不需要在触摸驱动里手动 swap/mirror。
- 如果实际屏幕方向相反，把 `board_tab5.c` 中的 `LV_DISP_ROT_90` 改为 `LV_DISP_ROT_270` 即可。
- 如果画面上下/左右镜像，需要同时调整触摸的坐标变换；当前配置对应 Tab5 标准横屏方向。
- 显示使用 ST7123 的 2-lane 1040 Mbps 配置和 80 MHz DPI 时钟；时序参数来自 M5GFX 的 Tab5 适配，包含 ST7123 对触摸工作很重要的 220 行 VFP。

> 界面文本和串口数据都使用 UTF-8。终端字形来自 Noto Sans SC 的常用中文字库，不依赖外部 HZK16 文件。

## 许可

- 本项目代码以 **GNU General Public License v3.0 (GPL-3.0)** 发布；完整条款见 [LICENSE](LICENSE)。版权归 `Liu-junxi1247` 所有。
- LVGL 8.4：MIT，见 `components/lvgl/LICENCE.txt`。
- 中文界面字体：Noto Sans SC 的子集，SIL Open Font License 1.1；见 `components/ui_font/NOTICE.md`。
- ST7123 初始化序列来自 LovyanGFX（FreeBSD License）。
- ESP-IDF / ESP-Hosted / esp_wifi_remote 及其依赖遵循各自原有许可证（主要为 Apache-2.0）。
