/**
 * @file ui.c
 * @brief Tab5 串口监视器的 LVGL 界面。
 *
 * 两个全屏页面：
 *   监视器页（启动默认）：终端铺满 1280x720，只有顶部 44 px 半透明 HUD；
 *   设置页：顶栏 + 连接/视图/监视器操作/流量卡片 + 手势提示。
 *
 *   监视器页 ── 手指从左向右滑 ──▶ 设置页
 *   设置页   ── 手指从右向左滑 ──▶ 监视器页
 *
 * 坐标以 1280x720 逻辑坐标写死，屏幕方向由 board_tab5.c 的
 * LV_DISP_ROT_90 负责。UI 对象和串口行缓冲只在 LVGL 任务中被修改。
 */

#include "ui.h"

#include <stdio.h>
#include <string.h>

#include "board_tab5.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "lvgl.h"
#include "serial_monitor.h"
#include "time_service.h"
#include "ui_font.h"
#include "wifi_manager.h"

/* 逻辑分辨率，必须和 board_tab5.h 的 BOARD_LCD_*_RES 保持一致。 */
#define UI_W 1280
#define UI_H 720

/* 发送页键盘面板的起始 Y；监视器可视区也截止到这里。 */
#define SEND_SHEET_Y 312

/* 深色终端配色：背景/卡片/边框/文字/强调色。 */
#define COL_BG        lv_color_hex(0x0A0F14)
#define COL_BAR       lv_color_hex(0x0D151D)
#define COL_PANEL     lv_color_hex(0x101922)
#define COL_PANEL_2   lv_color_hex(0x0B131B)
#define COL_BORDER    lv_color_hex(0x1D2C39)
#define COL_TEXT      lv_color_hex(0xDCE8F3)
#define COL_MUTED     lv_color_hex(0x7E91A3)
#define COL_FAINT     lv_color_hex(0x4E6172)
#define COL_ACCENT    lv_color_hex(0x2BE0B7)
#define COL_ACCENT_D  lv_color_hex(0x06271F)
#define COL_BLUE      lv_color_hex(0x5FB6FF)
#define COL_AMBER     lv_color_hex(0xFFB454)
#define COL_RED       lv_color_hex(0xFF6B6B)
#define COL_TERM_BG   lv_color_hex(0x05090D)
#define COL_TERM_TEXT lv_color_hex(0xFFFFFF)
#define COL_TERM_VERBOSE lv_color_hex(0xC792EA)

/* 80 行 * (191 字符 + 时间戳/换行余量)，给快照缓冲留足空间。 */
#define TERM_UI_LINES 80
#define TERM_CAP (TERM_UI_LINES * (192 + 32) + 512)

/* 复用的样式对象，减少每个控件的重复样式属性。 */
static lv_style_t s_card;
static lv_style_t s_btn;
static lv_style_t s_btn_pressed;
static lv_style_t s_dropdown;
static lv_style_t s_switch_knob;
static lv_style_t s_term_line;

/* 两个全屏页面：监视器主页和设置页。启动时只加载监视器。 */
static lv_obj_t *s_monitor_scr;
static lv_obj_t *s_settings_scr;
static lv_obj_t *s_monitor_hud;
static lv_obj_t *s_wifi_modal;
static lv_obj_t *s_wifi_kb;
static lv_obj_t *s_wifi_ssid_ta;
static lv_obj_t *s_wifi_pass_ta;
static lv_obj_t *s_wifi_modal_status;
static lv_obj_t *s_wifi_pass_btn;
static lv_obj_t *s_wifi_sw;
static lv_obj_t *s_wifi_btn;
static bool s_wifi_pass_visible;

/* 终端主体、逐行 label 列表、接收统计和操作按钮（监视器主页）。 */
static lv_obj_t *s_terminal_body;
static lv_obj_t *s_terminal_list;
static lv_obj_t *s_term_help_label;
static lv_obj_t *s_term_partial_label;
static uint32_t s_ui_line_total;
static uint32_t s_ui_line_count;
static uint32_t s_ui_committed_labels;
static lv_obj_t *s_term_rx_label;
static lv_obj_t *s_term_tx_label;
static lv_obj_t *s_serial_btn;
static lv_obj_t *s_serial_btn_label;
static lv_obj_t *s_clear_btn;
static lv_obj_t *s_compose_btn;

/* 设置页里的清空按钮和“顶部悬浮 / 纯终端”开关。 */
static lv_obj_t *s_settings_clear_btn;
static lv_obj_t *s_hud_sw;

/* 右侧 LINK 卡片：波特率/帧格式下拉框和连接状态。 */
static lv_obj_t *s_baud_dd;
static lv_obj_t *s_frame_dd;
static lv_obj_t *s_hex_sw;
static lv_obj_t *s_ts_sw;
static lv_obj_t *s_scroll_sw;
static lv_obj_t *s_font_dd;
static lv_obj_t *s_color_dd;
static lv_obj_t *s_brightness_slider;
static lv_obj_t *s_brightness_label;
static lv_obj_t *s_link_label;
static lv_obj_t *s_pins_label;
static lv_obj_t *s_rx_value;
static lv_obj_t *s_tx_value;
static lv_obj_t *s_drop_value;
static lv_obj_t *s_wifi_label;
static lv_obj_t *s_rtc_label;

/* 顶栏 LIVE 状态。 */
static lv_obj_t *s_live_dot;
static lv_obj_t *s_live_label;
static lv_obj_t *s_top_link_label;
static lv_obj_t *s_status_dot;
static lv_obj_t *s_status_label;
static lv_obj_t *s_heap_label;

/* 发送弹窗及其输入框/换行符选择。 */
static lv_obj_t *s_modal;
static lv_obj_t *s_send_ta;
static lv_obj_t *s_send_append_dd;

/* 终端快照缓冲（PSRAM），以及时间戳/自动滚动开关。 */
static char *s_term_text;
static size_t s_term_cap;
static bool s_timestamps;
static bool s_autoscroll = true;
/* 终端显示：字号下拉选择，以及 ESP-IDF 日志级别配色/纯白。 */
static const lv_font_t *s_term_font = &lv_font_zh_20_full;
static uint8_t s_term_font_px = 20;
static bool s_idf_colors = true;
/* 用户手动往上翻时暂停跟随底部，滑回底部后再恢复。 */
static bool s_follow_bottom = true;

/* UI 刷新节流和 RX/TX 活动灯的计时状态。 */
static uint32_t s_last_refresh_ms;
static uint32_t s_last_stats_ms;
static uint32_t s_last_line_version;
static bool s_term_pending;

/* 页面切换/手势函数在顶部声明，供顶栏和设置页的回调使用。 */
static void show_settings(void);
static void show_monitor(void);
static void wifi_modal_open(void);
static void wifi_modal_close(void);
static void switch_wifi_cb(lv_event_t *e);
static void show_monitor_cb(lv_event_t *e);
static void monitor_gesture_cb(lv_event_t *e);
static void enable_gesture_bubble(lv_obj_t *obj);

/* 下拉框选项和实际值必须一一对应，顺序不要随意调整。 */
static const uint32_t s_bauds[] = {
    9600, 19200, 38400, 57600, 115200, 230400, 460800, 921600, 1500000, 2000000,
};
static const char *s_baud_options =
    "9600\n19200\n38400\n57600\n115200\n230400\n460800\n921600\n1500000\n2000000";
static const char *s_frame_options = "8N1\n8E1\n8O1\n7E1\n7O1\n8N2";

/* 串口还没收到数据时显示的操作提示（使用内置的中文点阵字体）。 */
static const char *HELP_TEXT =
    "TAB5 串口监视器\n"
    "--------------------\n"
    "UART1 正在接收 GPIO53（RX）的数据。\n"
    "GPIO54 为发送脚。请使用 3.3V TTL 电平并共地。\n\n"
    "点击顶部“发送”可以发送数据。\n"
    "右侧开关控制时间戳、自动滚动和十六进制显示。";

/**
 * 初始化全局样式。
 *
 * 卡片/按钮/下拉框/开关旋钮的样式集中在这里，避免每个控件重复设置；
 * 个别强调色（主按钮、暂停状态）在创建控件时再覆盖。
 */
static void styles_init(void)
{
    lv_style_init(&s_card);
    lv_style_set_bg_color(&s_card, COL_PANEL);
    lv_style_set_bg_opa(&s_card, LV_OPA_COVER);
    lv_style_set_border_color(&s_card, COL_BORDER);
    lv_style_set_border_width(&s_card, 1);
    lv_style_set_radius(&s_card, 14);
    lv_style_set_pad_all(&s_card, 0);
    lv_style_set_shadow_width(&s_card, 18);
    lv_style_set_shadow_color(&s_card, lv_color_black());
    lv_style_set_shadow_opa(&s_card, LV_OPA_20);
    lv_style_set_shadow_ofs_y(&s_card, 7);

    lv_style_init(&s_btn);
    lv_style_set_bg_color(&s_btn, lv_color_hex(0x172531));
    lv_style_set_bg_opa(&s_btn, LV_OPA_COVER);
    lv_style_set_border_color(&s_btn, lv_color_hex(0x293B4A));
    lv_style_set_border_width(&s_btn, 1);
    lv_style_set_radius(&s_btn, 8);
    lv_style_set_pad_all(&s_btn, 0);
    lv_style_set_shadow_width(&s_btn, 0);

    lv_style_init(&s_btn_pressed);
    lv_style_set_bg_color(&s_btn_pressed, lv_color_hex(0x243746));
    lv_style_set_opa(&s_btn_pressed, LV_OPA_90);

    lv_style_init(&s_dropdown);
    lv_style_set_bg_color(&s_dropdown, lv_color_hex(0x0A1219));
    lv_style_set_bg_opa(&s_dropdown, LV_OPA_COVER);
    lv_style_set_border_color(&s_dropdown, lv_color_hex(0x243746));
    lv_style_set_border_width(&s_dropdown, 1);
    lv_style_set_radius(&s_dropdown, 8);
    lv_style_set_pad_left(&s_dropdown, 10);
    lv_style_set_pad_right(&s_dropdown, 8);
    lv_style_set_text_color(&s_dropdown, COL_TEXT);
    lv_style_set_text_font(&s_dropdown, &lv_font_zh_16);

    lv_style_init(&s_switch_knob);
    lv_style_set_bg_color(&s_switch_knob, lv_color_white());
    lv_style_set_bg_opa(&s_switch_knob, LV_OPA_COVER);
    lv_style_set_radius(&s_switch_knob, LV_RADIUS_CIRCLE);
    lv_style_set_pad_all(&s_switch_knob, 2);

    /* 每一行终端文字共用同一份样式；HEX 切换时只改样式并刷新控件。 */
    lv_style_init(&s_term_line);
    lv_style_set_text_font(&s_term_line, &lv_font_zh_20_full);
    lv_style_set_text_color(&s_term_line, COL_TERM_TEXT);
    lv_style_set_text_line_space(&s_term_line, 5);
    lv_style_set_pad_top(&s_term_line, 2);
    lv_style_set_pad_bottom(&s_term_line, 2);
    lv_style_set_pad_left(&s_term_line, 0);
    lv_style_set_pad_right(&s_term_line, 0);
    lv_style_set_border_width(&s_term_line, 0);
}

/**
 * 创建无内边距的文本标签。
 * 标签默认按内容自适应大小；需要换行的终端 label 会单独设置 width/long_mode。
 */
static lv_obj_t *make_label(lv_obj_t *parent, const char *text, const lv_font_t *font,
                            lv_color_t color, lv_coord_t x, lv_coord_t y)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_obj_remove_style_all(label);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, color, 0);
    lv_obj_set_pos(label, x, y);
    return label;
}

/* 创建 8x8 圆点，用作状态/活动指示灯。 */
static lv_obj_t *make_dot(lv_obj_t *parent, lv_coord_t x, lv_coord_t y, lv_color_t color)
{
    lv_obj_t *dot = lv_obj_create(parent);
    lv_obj_remove_style_all(dot);
    lv_obj_set_size(dot, 8, 8);
    lv_obj_set_pos(dot, x, y);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(dot, color, 0);
    lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
    lv_obj_set_style_shadow_width(dot, 7, 0);
    lv_obj_set_style_shadow_color(dot, color, 0);
    lv_obj_set_style_shadow_opa(dot, LV_OPA_40, 0);
    lv_obj_clear_flag(dot, LV_OBJ_FLAG_CLICKABLE);
    return dot;
}

/* 创建统一圆角/边框/阴影的卡片容器，内部由调用者绝对定位。 */
static lv_obj_t *make_card(lv_obj_t *parent, lv_coord_t x, lv_coord_t y, lv_coord_t w, lv_coord_t h)
{
    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_remove_style_all(card);
    lv_obj_add_style(card, &s_card, 0);
    lv_obj_set_pos(card, x, y);
    lv_obj_set_size(card, w, h);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    return card;
}

/**
 * 创建按钮。
 * primary=true 使用青绿色强调底，其余为深色次级按钮；文字由居中 label 承载，
 * 这样调用者可以通过 lv_obj_get_child(btn, 0) 修改文字/颜色。
 */
static lv_obj_t *make_button(lv_obj_t *parent, const char *text, lv_coord_t x, lv_coord_t y,
                             lv_coord_t w, lv_coord_t h, bool primary)
{
    lv_obj_t *btn = lv_btn_create(parent);
    lv_obj_remove_style_all(btn);
    lv_obj_add_style(btn, &s_btn, 0);
    lv_obj_add_style(btn, &s_btn_pressed, LV_STATE_PRESSED);
    lv_obj_set_pos(btn, x, y);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_ext_click_area(btn, 4);

    if (primary) {
        lv_obj_set_style_bg_color(btn, COL_ACCENT, 0);
        lv_obj_set_style_border_width(btn, 0, 0);
    }

    lv_obj_t *label = lv_label_create(btn);
    lv_obj_remove_style_all(label);
    lv_label_set_text(label, text);
    /* 所有按钮文字统一用 16 px 中文点阵字体；关闭按钮用“×”，不依赖图标字体。 */
    lv_obj_set_style_text_font(label, &lv_font_zh_16, 0);
    lv_obj_set_style_text_color(label, primary ? COL_ACCENT_D : COL_TEXT, 0);
    lv_obj_center(label);
    return btn;
}

/* 发送页和网络配置页共用的键盘配色：普通键/特殊键统一深色。 */
static void style_keyboard(lv_obj_t *kb)
{
    lv_obj_set_style_bg_color(kb, lv_color_hex(0x091117), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(kb, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(kb, 0, LV_PART_MAIN);
    lv_obj_set_style_bg_color(kb, lv_color_hex(0x172632), LV_PART_ITEMS);
    lv_obj_set_style_bg_opa(kb, LV_OPA_COVER, LV_PART_ITEMS);
    lv_obj_set_style_text_color(kb, COL_TEXT, LV_PART_ITEMS);
    lv_obj_set_style_text_font(kb, &lv_font_montserrat_20, LV_PART_ITEMS);
    lv_obj_set_style_border_width(kb, 0, LV_PART_ITEMS);
    lv_obj_set_style_radius(kb, 8, LV_PART_ITEMS);
    lv_obj_set_style_bg_color(kb, lv_color_hex(0x172632), LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_text_color(kb, COL_TEXT, LV_PART_ITEMS | LV_STATE_CHECKED);
}

/* 统一 44x24 开关的外观：深色轨道、青绿色选中态、白色旋钮。 */
static void make_switch_style(lv_obj_t *sw)
{
    lv_obj_set_size(sw, 44, 24);
    lv_obj_set_style_bg_color(sw, lv_color_hex(0x263746), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(sw, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(sw, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(sw, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(sw, COL_ACCENT, LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_set_style_bg_color(sw, lv_color_hex(0x0A1219), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(sw, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_add_style(sw, &s_switch_knob, LV_PART_KNOB);
    lv_obj_set_style_shadow_width(sw, 0, 0);
}

static void make_slider_style(lv_obj_t *slider)
{
    lv_obj_set_style_bg_color(slider, lv_color_hex(0x263746), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(slider, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(slider, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(slider, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_pad_all(slider, 0, LV_PART_MAIN);
    lv_obj_set_style_bg_color(slider, COL_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(slider, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(slider, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(slider, lv_color_white(), LV_PART_KNOB);
    lv_obj_set_style_bg_opa(slider, LV_OPA_COVER, LV_PART_KNOB);
    lv_obj_set_style_border_width(slider, 0, LV_PART_KNOB);
    lv_obj_set_style_radius(slider, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_pad_all(slider, 4, LV_PART_KNOB);
    lv_obj_set_style_shadow_width(slider, 0, 0);
}

/**
 * 下拉框展开时给弹出列表设置中文字体。
 *
 * LVGL 在打开列表后会向 dropdown 发送 LV_EVENT_READY，并注释
 * “To allow styling the list”，这里利用该事件给列表补上字体和配色，
 * 否则“无 / LF / CR / CRLF”里的中文会使用默认英文字体而显示为方块。
 */
static void dropdown_ready_cb(lv_event_t *e)
{
    lv_obj_t *dd = lv_event_get_target(e);
    lv_obj_t *list = lv_dropdown_get_list(dd);
    if (list == NULL) {
        return;
    }
    lv_obj_set_style_text_font(list, &lv_font_zh_16, 0);
    lv_obj_set_style_text_color(list, COL_TEXT, 0);
    lv_obj_set_style_bg_color(list, COL_PANEL, 0);
    lv_obj_set_style_border_color(list, COL_BORDER, 0);
}

/* 下拉框主区域配色/字体；展开列表由 dropdown_ready_cb 单独处理。 */
static void make_dropdown_style(lv_obj_t *dd)
{
    lv_obj_add_style(dd, &s_dropdown, LV_PART_MAIN);
    lv_obj_set_style_text_color(dd, COL_TEXT, LV_PART_MAIN);
    lv_obj_set_style_text_color(dd, COL_MUTED, LV_PART_INDICATOR);
    /* 下拉箭头是 FontAwesome 图标，必须用 Montserrat，不能用中文字库。 */
    lv_obj_set_style_text_font(dd, &lv_font_montserrat_16, LV_PART_INDICATOR);
    lv_obj_add_event_cb(dd, dropdown_ready_cb, LV_EVENT_READY, NULL);
}

/* 创建一个全屏、无滚动、统一深色背景的 LVGL screen。 */
static lv_obj_t *make_screen(void)
{
    lv_obj_t *scr = lv_obj_create(NULL);
    lv_obj_remove_style_all(scr);
    lv_obj_set_style_bg_color(scr, COL_BG, 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    return scr;
}

/* 手动翻到历史位置时暂停跟随；滑回底部后恢复自动跟随。 */
static void terminal_scroll_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (s_terminal_body == NULL) {
        return;
    }
    if (code == LV_EVENT_SCROLL_BEGIN) {
        s_follow_bottom = false;
    } else if (code == LV_EVENT_SCROLL_END) {
        if (lv_obj_get_scroll_bottom(s_terminal_body) <= 2) {
            s_follow_bottom = true;
        }
    }
}

/**
 * 监视器全屏终端。
 *
 * 终端卡片从 (0,0) 铺满 1280x720，无圆角、无边框、无外边距；
 * 顶部的状态/按钮是半透明 HUD 浮层，不占用终端布局。
 * 正文用 flex 列容器装独立的行 label，LVGL 只绘制可见行。
 */
static void terminal_create(lv_obj_t *scr)
{
    lv_obj_t *card = make_card(scr, 0, 0, 1280, 720);
    lv_obj_set_style_bg_color(card, COL_TERM_BG, 0);
    lv_obj_set_style_radius(card, 0, 0);
    lv_obj_set_style_border_width(card, 0, 0);
    lv_obj_set_style_shadow_width(card, 0, 0);
    lv_obj_set_style_clip_corner(card, false, 0);

    s_terminal_body = lv_obj_create(card);
    lv_obj_remove_style_all(s_terminal_body);
    /* 从 HUD 下方开始并裁切，滚动内容不会跑到 HUD 文字下面。 */
    lv_obj_set_pos(s_terminal_body, 0, 48);
    lv_obj_set_size(s_terminal_body, 1280, 720 - 48);
    lv_obj_set_style_bg_color(s_terminal_body, COL_TERM_BG, 0);
    lv_obj_set_style_bg_opa(s_terminal_body, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_left(s_terminal_body, 18, 0);
    lv_obj_set_style_pad_right(s_terminal_body, 18, 0);
    lv_obj_set_style_pad_top(s_terminal_body, 0, 0);
    lv_obj_set_style_pad_bottom(s_terminal_body, 12, 0);
    lv_obj_set_scroll_dir(s_terminal_body, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_terminal_body, LV_SCROLLBAR_MODE_ACTIVE);
    lv_obj_set_style_width(s_terminal_body, 4, LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_color(s_terminal_body, lv_color_hex(0x2C4050), LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_opa(s_terminal_body, LV_OPA_COVER, LV_PART_SCROLLBAR);
    lv_obj_set_style_radius(s_terminal_body, 2, LV_PART_SCROLLBAR);

    lv_obj_add_event_cb(s_terminal_body, terminal_scroll_cb, LV_EVENT_SCROLL_BEGIN, NULL);
    lv_obj_add_event_cb(s_terminal_body, terminal_scroll_cb, LV_EVENT_SCROLL_END, NULL);

    s_terminal_list = lv_obj_create(s_terminal_body);
    lv_obj_remove_style_all(s_terminal_list);
    lv_obj_set_width(s_terminal_list, lv_pct(100));
    lv_obj_set_height(s_terminal_list, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(s_terminal_list, 0, 0);
    lv_obj_clear_flag(s_terminal_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(s_terminal_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_terminal_list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
}

/**
 * 监视器顶部半透明 HUD。
 *
 * 只放必要信息：串口状态、运行状态、波特率、RX/TX 活动灯、接收字节、
 * 以及串口开关/清空/发送按钮。HUD 覆盖在终端上方 44 px，终端本身仍是
 * 1280x720 全屏。
 */
static void monitor_hud_create(lv_obj_t *scr)
{
    lv_obj_t *hud = lv_obj_create(scr);
    s_monitor_hud = hud;
    lv_obj_remove_style_all(hud);
    lv_obj_set_size(hud, 1280, 44);
    lv_obj_set_pos(hud, 0, 0);
    /* 透明 HUD：终端背景从屏幕边缘铺满，只保留悬浮的状态文字/按钮。 */
    lv_obj_set_style_bg_opa(hud, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(hud, 0, 0);
    lv_obj_clear_flag(hud, LV_OBJ_FLAG_SCROLLABLE);

    s_status_dot = make_dot(hud, 16, 18, COL_ACCENT);
    s_status_label = make_label(hud, "串口就绪", &lv_font_zh_16, COL_TEXT, 30, 11);

    s_live_dot = make_dot(hud, 140, 18, COL_ACCENT);
    s_live_label = make_label(hud, "运行", &lv_font_zh_16, COL_ACCENT, 152, 11);
    lv_obj_set_style_text_letter_space(s_live_label, 1, 0);
    s_top_link_label = make_label(hud, "115200 8N1", &lv_font_zh_16, COL_MUTED, 210, 11);

    s_term_rx_label = make_label(hud, "0 B", &lv_font_zh_16, COL_FAINT, 340, 11);
    s_term_tx_label = make_label(hud, "0 B", &lv_font_zh_16, COL_FAINT, 480, 11);

    s_heap_label = make_label(hud, "内存 ---", &lv_font_zh_16, COL_FAINT, 600, 11);

    s_serial_btn = make_button(hud, "串口已开启", 936, 6, 140, 32, false);
    s_serial_btn_label = lv_obj_get_child(s_serial_btn, 0);
    s_clear_btn = make_button(hud, "清空", 1084, 6, 84, 32, false);
    s_compose_btn = make_button(hud, "发送", 1176, 6, 88, 32, false);

    lv_obj_move_foreground(hud);
}

/* 生成设置页的一行“文字 + 开关”。 */
static void switch_row(lv_obj_t *card, const char *text, lv_coord_t y, lv_coord_t switch_x,
                       lv_obj_t **out_switch, bool checked)
{
    make_label(card, text, &lv_font_zh_16, COL_TEXT, 16, y + 3);
    lv_obj_t *sw = lv_switch_create(card);
    make_switch_style(sw);
    lv_obj_set_pos(sw, switch_x, y);
    if (checked) {
        lv_obj_add_state(sw, LV_STATE_CHECKED);
    }
    *out_switch = sw;
}

static void update_wifi_button(bool enabled)
{
    if (s_wifi_btn == NULL) {
        return;
    }
    if (enabled) {
        lv_obj_clear_state(s_wifi_btn, LV_STATE_DISABLED);
    } else {
        lv_obj_add_state(s_wifi_btn, LV_STATE_DISABLED);
    }
    lv_obj_set_style_opa(s_wifi_btn, enabled ? LV_OPA_COVER : LV_OPA_40, 0);
}

static void wifi_config_cb(lv_event_t *e)
{
    (void)e;
    if (wifi_manager_is_enabled()) {
        wifi_modal_open();
    }
}

static void switch_wifi_cb(lv_event_t *e)
{
    lv_obj_t *sw = lv_event_get_target(e);
    bool enable = lv_obj_has_state(sw, LV_STATE_CHECKED);
    esp_err_t err = wifi_manager_set_enabled(enable);
    if (err != ESP_OK && enable) {
        lv_obj_clear_state(sw, LV_STATE_CHECKED);
        enable = false;
    }
    update_wifi_button(enable);
    if (!enable && s_wifi_modal != NULL) {
        wifi_modal_close();
    }
}

/* 连接失败或取消配网时，强制把 WiFi 开关拨回左边并停止射频。 */
static void wifi_ui_turn_off(void)
{
    if (s_wifi_sw != NULL) {
        lv_obj_clear_state(s_wifi_sw, LV_STATE_CHECKED);
    }
    update_wifi_button(false);
    (void)wifi_manager_set_enabled(false);
}

/**
 * 设置页：独立的全屏页面，由监视器页从左向右滑动进入。
 *
 * 两列布局：
 *   左列：连接（波特率/帧格式/引脚）、视图（时间戳/滚动/HEX）；
 *   右列：监视器操作（悬浮开关/清空）、流量统计、手势说明。
 */
static void settings_screen_create(void)
{
    lv_obj_t *scr = s_settings_scr;

    /* 设置页顶栏 */
    lv_obj_t *bar = lv_obj_create(scr);
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, UI_W, 72);
    lv_obj_set_pos(bar, 0, 0);
    lv_obj_set_style_bg_color(bar, COL_BAR, 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(bar, COL_BORDER, 0);
    lv_obj_set_style_border_width(bar, 1, 0);
    lv_obj_set_style_border_side(bar, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *back = make_button(bar, "返回", 16, 18, 90, 36, false);
    lv_obj_add_event_cb(back, show_monitor_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *title = make_label(bar, "设置", &lv_font_zh_20, COL_TEXT, 124, 10);
    lv_obj_set_style_text_letter_space(title, 2, 0);
    make_label(bar, "串口监视器设置", &lv_font_zh_16, COL_MUTED, 125, 40);

    /* 左列：连接 */
    lv_obj_t *link = make_card(scr, 16, 84, 600, 250);
    make_label(link, "连接", &lv_font_zh_16, COL_MUTED, 16, 12);
    make_dot(link, 16, 50, COL_ACCENT);
    s_link_label = make_label(link, "UART1   115200 8N1", &lv_font_zh_16, COL_TEXT, 32, 42);

    make_label(link, "波特率", &lv_font_zh_16, COL_FAINT, 16, 82);
    s_baud_dd = lv_dropdown_create(link);
    make_dropdown_style(s_baud_dd);
    lv_dropdown_set_options(s_baud_dd, s_baud_options);
    lv_dropdown_set_selected(s_baud_dd, 4);
    lv_obj_set_pos(s_baud_dd, 16, 102);
    lv_obj_set_size(s_baud_dd, 250, 42);

    make_label(link, "帧格式", &lv_font_zh_16, COL_FAINT, 284, 82);
    s_frame_dd = lv_dropdown_create(link);
    make_dropdown_style(s_frame_dd);
    lv_dropdown_set_options(s_frame_dd, s_frame_options);
    lv_dropdown_set_selected(s_frame_dd, 0);
    lv_obj_set_pos(s_frame_dd, 284, 102);
    lv_obj_set_size(s_frame_dd, 200, 42);

    s_pins_label = make_label(link, "接收 GPIO53   发送 GPIO54   3.3V  |  UTF-8", &lv_font_zh_16,
                              COL_MUTED, 16, 170);
    (void)s_pins_label;
    s_rtc_label = make_label(link, "时间: --", &lv_font_zh_16, COL_FAINT, 16, 198);

    /* 左列：视图。三个开关分散到三行，避免挤在一起。 */
    lv_obj_t *view = make_card(scr, 16, 350, 600, 240);
    make_label(view, "视图", &lv_font_zh_16, COL_MUTED, 16, 12);
    switch_row(view, "时间戳", 48, 540, &s_ts_sw, false);
    switch_row(view, "自动滚动", 98, 540, &s_scroll_sw, true);
    switch_row(view, "十六进制", 148, 540, &s_hex_sw, false);
    make_label(view, "亮度", &lv_font_zh_16, COL_TEXT, 16, 196);
    s_brightness_slider = lv_slider_create(view);
    make_slider_style(s_brightness_slider);
    lv_slider_set_range(s_brightness_slider, 1, 100);
    lv_slider_set_value(s_brightness_slider, BOARD_BACKLIGHT_DEFAULT, LV_ANIM_OFF);
    lv_obj_set_pos(s_brightness_slider, 96, 195);
    lv_obj_set_size(s_brightness_slider, 360, 22);
    char brightness_text[8];
    snprintf(brightness_text, sizeof(brightness_text), "%u%%", BOARD_BACKLIGHT_DEFAULT);
    s_brightness_label = make_label(view, brightness_text, &lv_font_zh_16, COL_ACCENT, 480, 196);

    /* 左列：终端字号和日志配色。 */
    lv_obj_t *display = make_card(scr, 16, 606, 600, 90);
    make_label(display, "终端显示", &lv_font_zh_16, COL_MUTED, 16, 12);
    make_label(display, "字号", &lv_font_zh_16, COL_FAINT, 16, 44);
    s_font_dd = lv_dropdown_create(display);
    make_dropdown_style(s_font_dd);
    lv_dropdown_set_options(s_font_dd, "16 px\n20 px\n24 px");
    lv_dropdown_set_selected(s_font_dd, 1);
    lv_dropdown_set_dir(s_font_dd, LV_DIR_TOP);
    lv_obj_set_pos(s_font_dd, 76, 32);
    lv_obj_set_size(s_font_dd, 130, 42);
    make_label(display, "颜色", &lv_font_zh_16, COL_FAINT, 230, 44);
    s_color_dd = lv_dropdown_create(display);
    make_dropdown_style(s_color_dd);
    lv_dropdown_set_options(s_color_dd, "ESP-IDF 样式\n白色");
    lv_dropdown_set_selected(s_color_dd, 0);
    lv_dropdown_set_dir(s_color_dd, LV_DIR_TOP);
    lv_obj_set_pos(s_color_dd, 290, 32);
    lv_obj_set_size(s_color_dd, 290, 42);

    /* 右列：监视器操作。顶部悬浮开关和清空按钮都放在这里。 */
    lv_obj_t *ops = make_card(scr, 632, 84, 632, 250);
    make_label(ops, "监视器操作", &lv_font_zh_16, COL_MUTED, 16, 12);
    switch_row(ops, "顶部悬浮", 48, 540, &s_hud_sw, true);
    make_label(ops, "行尾", &lv_font_zh_16, COL_FAINT, 16, 112);
    s_send_append_dd = lv_dropdown_create(ops);
    make_dropdown_style(s_send_append_dd);
    lv_dropdown_set_options(s_send_append_dd, "无\nLF\nCR\nCRLF");
    /* 默认 LF：与参考工程一致，S3 端 readStringUntil('\n') 才能结束一行。 */
    lv_dropdown_set_selected(s_send_append_dd, 1);
    lv_obj_set_pos(s_send_append_dd, 96, 100);
    lv_obj_set_size(s_send_append_dd, 170, 46);
    s_settings_clear_btn = make_button(ops, "清空", 300, 100, 300, 46, false);
    make_label(ops, "关闭顶部悬浮后为纯终端画面，清空仍在这里", &lv_font_zh_16,
               COL_FAINT, 16, 172);

    /* 右列：流量 */
    lv_obj_t *stats = make_card(scr, 632, 350, 632, 180);
    make_label(stats, "流量", &lv_font_zh_16, COL_MUTED, 16, 12);
    make_label(stats, "接收", &lv_font_zh_16, COL_MUTED, 16, 52);
    make_label(stats, "发送", &lv_font_zh_16, COL_MUTED, 16, 90);
    make_label(stats, "丢弃", &lv_font_zh_16, COL_MUTED, 16, 128);
    s_rx_value = make_label(stats, "0 B", &lv_font_zh_16, COL_ACCENT, 0, 52);
    s_tx_value = make_label(stats, "0 B", &lv_font_zh_16, COL_BLUE, 0, 90);
    s_drop_value = make_label(stats, "0 B", &lv_font_zh_16, COL_FAINT, 0, 128);
    lv_obj_align(s_rx_value, LV_ALIGN_TOP_RIGHT, -16, 52);
    lv_obj_align(s_tx_value, LV_ALIGN_TOP_RIGHT, -16, 90);
    lv_obj_align(s_drop_value, LV_ALIGN_TOP_RIGHT, -16, 128);

    /* 右列：独立的 WiFi 区域，包含开关、状态和配置入口。 */
    lv_obj_t *wifi_card = make_card(scr, 632, 546, 632, 150);
    make_label(wifi_card, "WiFi", &lv_font_zh_16, COL_MUTED, 16, 12);
    s_wifi_sw = lv_switch_create(wifi_card);
    make_switch_style(s_wifi_sw);
    lv_obj_set_pos(s_wifi_sw, 540, 10);
    /* 每次开机默认关闭，不持久化开关状态。 */
    lv_obj_add_event_cb(s_wifi_sw, switch_wifi_cb, LV_EVENT_VALUE_CHANGED, NULL);
    s_wifi_label = make_label(wifi_card, "未配置", &lv_font_zh_16, COL_FAINT, 16, 44);
    lv_obj_set_width(s_wifi_label, 450);
    lv_label_set_long_mode(s_wifi_label, LV_LABEL_LONG_DOT);
    s_wifi_btn = make_button(wifi_card, "配置", 480, 90, 120, 44, false);
    lv_obj_add_event_cb(s_wifi_btn, wifi_config_cb, LV_EVENT_CLICKED, NULL);
    update_wifi_button(false);
}

/* 同步 LINK 卡片和监视器 HUD 上的“波特率 + 帧格式”文字。 */
static void update_link_ui(void)
{
    serial_stats_t st = serial_monitor_get_stats();
    char buf[64];

    snprintf(buf, sizeof(buf), "UART1   %lu %s", (unsigned long)st.baud,
             serial_monitor_frame_name(st.frame));
    lv_label_set_text(s_link_label, buf);

    snprintf(buf, sizeof(buf), "%lu %s", (unsigned long)st.baud,
             serial_monitor_frame_name(st.frame));
    lv_label_set_text(s_top_link_label, buf);
}

/* ESP-IDF 日志级别整行配色：E=红、W=黄、I=绿、D=蓝、V=紫。 */
static lv_color_t term_line_color(const char *text)
{
    if (!s_idf_colors || text == NULL) {
        return COL_TERM_TEXT;
    }
    const char *p = text;
    while (*p == ' ') {
        p++;
    }
    /* 时间戳开关打开时，行首可能还有 "[HH:MM:SS] "。 */
    if (*p == '[') {
        const char *end = strchr(p, ']');
        if (end != NULL) {
            p = end + 1;
            while (*p == ' ') {
                p++;
            }
        }
    }
    if (p[0] != '\0' && p[1] == ' ' && p[2] == '(') {
        switch (p[0]) {
        case 'E':
            return COL_RED;
        case 'W':
            return COL_AMBER;
        case 'I':
            return COL_ACCENT;
        case 'D':
            return COL_BLUE;
        case 'V':
            return COL_TERM_VERBOSE;
        default:
            break;
        }
    }
    return COL_TERM_TEXT;
}

/* 创建一行终端 label；宽度跟随容器，高度按内容自适应。 */
static lv_obj_t *term_line_create(const char *text)
{
    lv_obj_t *label = lv_label_create(s_terminal_list);
    lv_obj_remove_style_all(label);
    lv_obj_add_style(label, &s_term_line, 0);
    lv_obj_set_width(label, lv_pct(100));
    lv_obj_set_height(label, LV_SIZE_CONTENT);
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_color(label, term_line_color(text), 0);
    return label;
}

static void term_labels_clear(void)
{
    if (s_terminal_list != NULL) {
        lv_obj_clean(s_terminal_list);
    }
    s_term_help_label = NULL;
    s_term_partial_label = NULL;
    s_ui_committed_labels = 0;
    s_ui_line_count = 0;
    s_ui_line_total = 0;
}

/* 把快照按 '\n' 切分为独立行；最后结尾换行不会产生额外空行。 */
static uint32_t term_split_lines(char *text, const char **ptrs, uint16_t *lens, uint32_t max)
{
    uint32_t n = 0;
    char *p = text;
    while (*p != '\0' && n < max) {
        char *e = strchr(p, '\n');
        if (e == NULL) {
            ptrs[n] = p;
            lens[n] = (uint16_t)strlen(p);
            n++;
            break;
        }
        *e = '\0';
        ptrs[n] = p;
        lens[n] = (uint16_t)(e - p);
        n++;
        p = e + 1;
    }
    return n;
}

/**
 * 同步终端行。
 *
 * 不再每次重排一个几十 KB 的大 label：新增完整行时只增删行 label，
 * 半行到达时只更新最后一行。滚动时 LVGL 只需处理视口内的子对象。
 */
static void refresh_terminal(bool force)
{
    if (s_terminal_list == NULL || s_term_text == NULL) {
        return;
    }
    if (serial_monitor_is_paused() && !force) {
        return;
    }

    uint32_t total = 0;
    uint32_t count = 0;
    size_t len = serial_monitor_snapshot(s_term_text, s_term_cap, s_timestamps,
                                         &total, &count);
    const char *ptrs[TERM_UI_LINES + 2];
    uint16_t lens[TERM_UI_LINES + 2];
    uint32_t n = 0;
    if (len > 0) {
        n = term_split_lines(s_term_text, ptrs, lens, TERM_UI_LINES + 2);
    }
    bool has_partial = n > count;

    bool rebuild = force ||
                   (s_term_help_label != NULL && (total > 0 || n > 0)) ||
                   total < s_ui_line_total || count < s_ui_line_count ||
                   s_ui_committed_labels != (s_ui_line_count > TERM_UI_LINES ?
                                             TERM_UI_LINES : s_ui_line_count);
    uint32_t delta = total >= s_ui_line_total ? total - s_ui_line_total : 0;
    if (delta > count) {
        rebuild = true;
    }

    if (rebuild) {
        term_labels_clear();
        if (count == 0 && n == 0) {
            s_term_help_label = term_line_create(HELP_TEXT);
        } else {
            for (uint32_t i = 0; i < count; ++i) {
                term_line_create(ptrs[i]);
            }
            s_ui_committed_labels = count;
            if (has_partial) {
                s_term_partial_label = term_line_create(ptrs[count]);
            }
        }
        s_ui_line_total = total;
        s_ui_line_count = count;
    } else {
        if (delta > 0) {
            /* 旧半行已经变成完整行，重新创建尾部，避免行顺序错位。 */
            if (s_term_partial_label != NULL) {
                lv_obj_del(s_term_partial_label);
                s_term_partial_label = NULL;
            }
            while (s_ui_committed_labels + delta > TERM_UI_LINES &&
                   s_ui_committed_labels > 0) {
                lv_obj_del(lv_obj_get_child(s_terminal_list, 0));
                s_ui_committed_labels--;
            }
            uint32_t start = count - delta;
            for (uint32_t i = start; i < count; ++i) {
                term_line_create(ptrs[i]);
            }
            s_ui_committed_labels += delta;
            s_ui_line_total = total;
            if (has_partial) {
                s_term_partial_label = term_line_create(ptrs[count]);
            }
        } else if (has_partial) {
            if (s_term_partial_label == NULL) {
                s_term_partial_label = term_line_create(ptrs[count]);
            } else if (strcmp(lv_label_get_text(s_term_partial_label), ptrs[count]) != 0) {
                lv_label_set_text(s_term_partial_label, ptrs[count]);
                lv_obj_set_style_text_color(s_term_partial_label,
                                            term_line_color(ptrs[count]), 0);
            }
        } else if (s_term_partial_label != NULL) {
            lv_obj_del(s_term_partial_label);
            s_term_partial_label = NULL;
        }
        s_ui_line_count = count;
    }

    if (s_autoscroll && s_follow_bottom) {
        lv_obj_update_layout(s_terminal_body);
        lv_obj_scroll_to_y(s_terminal_body, LV_COORD_MAX, LV_ANIM_OFF);
    }
}

/**
 * 发送页打开时把终端可视区缩到键盘上方，避免最新几行被键盘盖住。
 * 关闭发送页后恢复整屏视口。
 */
static void set_terminal_compose_view(bool composing)
{
    if (s_terminal_body == NULL) {
        return;
    }
    lv_obj_set_height(s_terminal_body,
                      (composing ? SEND_SHEET_Y : UI_H) - 48);
    lv_obj_set_style_pad_bottom(s_terminal_body, composing ? 8 : 12, 0);
    lv_obj_invalidate(s_terminal_body);
    if (s_autoscroll && s_follow_bottom) {
        lv_obj_update_layout(s_terminal_body);
        lv_obj_scroll_to_y(s_terminal_body, LV_COORD_MAX, LV_ANIM_OFF);
    }
}

/* 更新顶部“串口已开启/串口已关闭”按钮的文案和颜色。 */
static void update_serial_button(void)
{
    if (s_serial_btn_label == NULL) {
        return;
    }
    bool enabled = serial_monitor_is_enabled();
    lv_label_set_text(s_serial_btn_label, enabled ? "串口已开启" : "串口已关闭");
    lv_obj_set_style_bg_color(s_serial_btn,
                              enabled ? lv_color_hex(0x0B2A23) : lv_color_hex(0x2A1414), 0);
    lv_obj_set_style_text_color(s_serial_btn_label, enabled ? COL_ACCENT : COL_RED, 0);
}

/* 根据串口开关/触摸状态切换 HUD 状态和 LIVE 指示。 */
static void update_status_bar(void)
{
    serial_stats_t st = serial_monitor_get_stats();
    char buf[64];

    if (!st.enabled) {
        lv_label_set_text(s_status_label, "串口已关闭");
        lv_obj_set_style_bg_color(s_status_dot, COL_RED, 0);
        lv_obj_set_style_shadow_color(s_status_dot, COL_RED, 0);
        lv_label_set_text(s_live_label, "关闭");
        lv_obj_set_style_text_color(s_live_label, COL_RED, 0);
        lv_obj_set_style_bg_color(s_live_dot, COL_RED, 0);
        lv_obj_set_style_shadow_color(s_live_dot, COL_RED, 0);
    } else if (st.paused) {
        lv_label_set_text(s_status_label, "显示已暂停");
        lv_obj_set_style_bg_color(s_status_dot, COL_AMBER, 0);
        lv_obj_set_style_shadow_color(s_status_dot, COL_AMBER, 0);
        lv_label_set_text(s_live_label, "暂停");
        lv_obj_set_style_text_color(s_live_label, COL_AMBER, 0);
        lv_obj_set_style_bg_color(s_live_dot, COL_AMBER, 0);
        lv_obj_set_style_shadow_color(s_live_dot, COL_AMBER, 0);
    } else {
        lv_label_set_text(s_status_label, board_touch_present() ? "串口就绪" : "串口就绪 / 无触摸");
        lv_obj_set_style_bg_color(s_status_dot, COL_ACCENT, 0);
        lv_obj_set_style_shadow_color(s_status_dot, COL_ACCENT, 0);
        lv_label_set_text(s_live_label, "运行");
        lv_obj_set_style_text_color(s_live_label, COL_ACCENT, 0);
        lv_obj_set_style_bg_color(s_live_dot, COL_ACCENT, 0);
        lv_obj_set_style_shadow_color(s_live_dot, COL_ACCENT, 0);
    }

    uint32_t heap_kb = heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024U;
    snprintf(buf, sizeof(buf), "内存 %lu KB   LVGL 8.4", (unsigned long)heap_kb);
    lv_label_set_text(s_heap_label, buf);
}

/**
 * 刷新 RX/TX/DROP 统计、WiFi/RTC 状态。
 * 每 250 ms 调用一次；WiFi 连接失败时自动把开关拨回左边。
 */
static void update_stats(void)
{
    if (wifi_manager_take_connect_failure() && wifi_manager_is_enabled()) {
        wifi_ui_turn_off();
        if (s_wifi_modal != NULL) {
            wifi_modal_close();
        }
    }

    serial_stats_t st = serial_monitor_get_stats();
    char buf[128];

    serial_monitor_format_bytes(buf, sizeof(buf), st.rx_bytes);
    lv_label_set_text(s_rx_value, buf);
    serial_monitor_format_bytes(buf, sizeof(buf), st.tx_bytes);
    lv_label_set_text(s_tx_value, buf);
    serial_monitor_format_bytes(buf, sizeof(buf), st.dropped_bytes);
    lv_label_set_text(s_drop_value, buf);

    snprintf(buf, sizeof(buf), "接收 %lu B", (unsigned long)st.rx_bytes);
    lv_label_set_text(s_term_rx_label, buf);
    snprintf(buf, sizeof(buf), "发送 %lu B", (unsigned long)st.tx_bytes);
    lv_label_set_text(s_term_tx_label, buf);

    char wifi[96];
    if (!wifi_manager_is_enabled()) {
        char saved_ssid[33] = {0};
        if (wifi_manager_get_credentials(saved_ssid, sizeof(saved_ssid), NULL, 0)) {
            snprintf(wifi, sizeof(wifi), "已保存 %s", saved_ssid);
        } else {
            strlcpy(wifi, "未配置", sizeof(wifi));
        }
    } else {
        wifi_manager_get_status(wifi, sizeof(wifi));
        if (wifi[0] == '\0') {
            strlcpy(wifi, "正在初始化", sizeof(wifi));
        }
    }
    lv_label_set_text(s_wifi_label, wifi);

    char time_buf[48];
    time_service_format_rtc(time_buf, sizeof(time_buf));
    snprintf(buf, sizeof(buf), "时间: %s", time_buf);
    lv_label_set_text(s_rtc_label, buf);

    update_link_ui();
    update_status_bar();
}

/* CLEAR：清空终端行缓冲和当前半行；硬件 FIFO 中的新数据会继续显示。 */
static void clear_event_cb(lv_event_t *e)
{
    (void)e;
    serial_monitor_clear();
    s_follow_bottom = true;
    refresh_terminal(true);
    s_term_pending = false;
}

/* 顶部串口开关：关闭时停掉 UART 接收并丢弃缓冲，开启后重新接收。 */
static void serial_toggle_cb(lv_event_t *e)
{
    (void)e;
    bool enable = !serial_monitor_is_enabled();
    serial_monitor_set_enabled(enable);
    serial_monitor_log(enable ? "串口已开启" : "串口已关闭");
    update_serial_button();
    update_status_bar();
    refresh_terminal(true);
    s_term_pending = false;
}

/**
 * 波特率下拉框回调。
 * 设置成功时写一条 LINK 系统消息；失败则把下拉框恢复成当前实际波特率。
 */
static void baud_event_cb(lv_event_t *e)
{
    (void)e;
    uint16_t idx = lv_dropdown_get_selected(s_baud_dd);
    if (idx >= sizeof(s_bauds) / sizeof(s_bauds[0])) {
        return;
    }
    if (serial_monitor_set_baud(s_bauds[idx])) {
        serial_monitor_log("连接  %lu 波特  %s", (unsigned long)s_bauds[idx],
                           serial_monitor_frame_name(serial_monitor_get_stats().frame));
        update_link_ui();
    } else {
        uint32_t current = serial_monitor_get_stats().baud;
        for (uint16_t i = 0; i < sizeof(s_bauds) / sizeof(s_bauds[0]); ++i) {
            if (s_bauds[i] == current) {
                lv_dropdown_set_selected(s_baud_dd, i);
                break;
            }
        }
    }
}

/* 帧格式下拉框回调；失败时恢复为当前实际帧格式。 */
static void frame_event_cb(lv_event_t *e)
{
    (void)e;
    uint16_t idx = lv_dropdown_get_selected(s_frame_dd);
    if (idx >= SERIAL_FRAME_COUNT) {
        return;
    }
    if (serial_monitor_set_frame((serial_frame_t)idx)) {
        serial_monitor_log("帧格式  %s", serial_monitor_frame_name((serial_frame_t)idx));
        update_link_ui();
    } else {
        lv_dropdown_set_selected(s_frame_dd, serial_monitor_get_stats().frame);
    }
}

/* 时间戳开关：只改变渲染前缀，历史行的时间仍然保留。 */
/**
 * “顶部悬浮”开关：
 *   开 = 显示透明 HUD，终端从 y=48 开始；
 *   关 = 隐藏 HUD，终端移到 y=0、铺满整屏，不再留黑边。
 * 清空按钮始终保留在设置页的“监视器操作”卡片里。
 */
static void switch_hud_cb(lv_event_t *e)
{
    lv_obj_t *sw = lv_event_get_target(e);
    bool show = lv_obj_has_state(sw, LV_STATE_CHECKED);
    if (s_monitor_hud != NULL) {
        if (show) {
            lv_obj_clear_flag(s_monitor_hud, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_monitor_hud, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (s_terminal_body != NULL) {
        lv_obj_set_y(s_terminal_body, show ? 48 : 0);
        lv_obj_set_height(s_terminal_body, show ? UI_H - 48 : UI_H);
        lv_obj_set_style_pad_top(s_terminal_body, 0, 0);
        if (s_autoscroll && s_follow_bottom) {
            lv_obj_update_layout(s_terminal_body);
            lv_obj_scroll_to_y(s_terminal_body, LV_COORD_MAX, LV_ANIM_OFF);
        }
        lv_obj_invalidate(s_terminal_body);
    }
}

static void switch_timestamp_cb(lv_event_t *e)
{
    lv_obj_t *sw = lv_event_get_target(e);
    s_timestamps = lv_obj_has_state(sw, LV_STATE_CHECKED);
    refresh_terminal(true);
    s_term_pending = false;
}

/* 自动滚动开关；重新打开时立即滚到最新一行。 */
static void switch_scroll_cb(lv_event_t *e)
{
    lv_obj_t *sw = lv_event_get_target(e);
    s_autoscroll = lv_obj_has_state(sw, LV_STATE_CHECKED);
    s_follow_bottom = s_autoscroll;
    if (s_autoscroll) {
        lv_obj_update_layout(s_terminal_body);
        lv_obj_scroll_to_y(s_terminal_body, LV_COORD_MAX, LV_ANIM_OFF);
    }
}

/**
 * ASCII/HEX 切换。
 * HEX 模式固定使用 16 px 等宽字体；ASCII 模式使用下拉框选择的字号。
 */
static void apply_terminal_font(void)
{
    bool hex = s_hex_sw != NULL && lv_obj_has_state(s_hex_sw, LV_STATE_CHECKED);
    lv_style_set_text_font(&s_term_line, hex ? &lv_font_unscii_16 : s_term_font);
    uint8_t space = 5;
    if (hex) {
        space = 2;
    } else if (s_term_font_px == 16) {
        space = 4;
    } else if (s_term_font_px == 24) {
        space = 6;
    }
    lv_style_set_text_line_space(&s_term_line, space);
    lv_obj_report_style_change(&s_term_line);
}

static void terminal_font_cb(lv_event_t *e)
{
    lv_obj_t *dd = lv_event_get_target(e);
    uint16_t selected = lv_dropdown_get_selected(dd);
    if (selected == 0) {
        s_term_font = &lv_font_zh_16_full;
        s_term_font_px = 16;
    } else if (selected == 2) {
        s_term_font = &lv_font_zh_24_full;
        s_term_font_px = 24;
    } else {
        s_term_font = &lv_font_zh_20_full;
        s_term_font_px = 20;
    }
    apply_terminal_font();
    refresh_terminal(true);
    s_term_pending = false;
}

static void terminal_color_cb(lv_event_t *e)
{
    lv_obj_t *dd = lv_event_get_target(e);
    s_idf_colors = lv_dropdown_get_selected(dd) == 0;
    refresh_terminal(true);
    s_term_pending = false;
}

static void switch_hex_cb(lv_event_t *e)
{
    lv_obj_t *sw = lv_event_get_target(e);
    bool on = lv_obj_has_state(sw, LV_STATE_CHECKED);
    serial_monitor_set_hex(on);
    apply_terminal_font();
    refresh_terminal(true);
    s_term_pending = false;
}

static void brightness_cb(lv_event_t *e)
{
    lv_obj_t *slider = lv_event_get_target(e);
    int value = lv_slider_get_value(slider);
    board_set_backlight((uint8_t)value);
    if (s_brightness_label != NULL) {
        char buf[8];
        snprintf(buf, sizeof(buf), "%d%%", value);
        lv_label_set_text(s_brightness_label, buf);
    }
}

/**
 * 关闭发送页面。
 *
 * 使用 lv_obj_del_async 而不是直接在按钮事件里 delete，避免 LVGL 还在
 * 遍历该对象的事件链时释放内存；关闭后刷新一次终端，把发送期间背后
 * 积累的数据显示出来。
 */
static void close_modal(void)
{
    if (s_modal == NULL) {
        return;
    }
    lv_obj_t *modal = s_modal;
    s_modal = NULL;
    s_send_ta = NULL;
    /* 先隐藏，避免异步删除前的旧遮罩继续吃掉下一次触摸。 */
    lv_obj_add_flag(modal, LV_OBJ_FLAG_HIDDEN);
    set_terminal_compose_view(false);
    /* 行尾下拉框属于设置页，不能随发送页面删除。 */
    lv_obj_del_async(modal);
    refresh_terminal(true);
    s_term_pending = false;
}

/* 弹窗右上角 X / CANCEL 的通用关闭回调。 */
static void modal_close_cb(lv_event_t *e)
{
    /* 只处理真正点在遮罩空白处的点击，避免子控件事件冒泡误关页面。 */
    if (lv_event_get_target(e) != s_modal) {
        return;
    }
    close_modal();
}

/* 把发送内容转成一行可读的 TX 日志，控制字符替换成空格。 */
static void log_tx_text(const char *text)
{
    char safe[120];
    size_t n = strlen(text);
    if (n > sizeof(safe) - 1) {
        n = sizeof(safe) - 1;
    }
    for (size_t i = 0; i < n; ++i) {
        char c = text[i];
        safe[i] = (c == '\r' || c == '\n' || c == '\t') ? ' ' : c;
    }
    safe[n] = '\0';
    if (n == 0) {
        return;
    }
    serial_monitor_log("发送  %s", safe);
}

/**
 * SEND：取出文本，按下拉框追加 None/LF/CR/CRLF，然后写入 UART1。
 *
 * 输入上限 240 字节，payload 留 2 字节给 CRLF；发送后追加一条 TX 日志，
 * 让用户知道刚才发出去的内容。
 */
static void send_action_cb(lv_event_t *e)
{
    (void)e;
    const char *text = lv_textarea_get_text(s_send_ta);
    if (text == NULL) {
        close_modal();
        return;
    }

    char payload[260];
    size_t len = strlen(text);
    if (len > 240) {
        len = 240;
    }
    memcpy(payload, text, len);

    uint16_t append_idx = lv_dropdown_get_selected(s_send_append_dd);
    if (append_idx == 1) {
        payload[len++] = '\n';
    } else if (append_idx == 2) {
        payload[len++] = '\r';
    } else if (append_idx == 3) {
        payload[len++] = '\r';
        payload[len++] = '\n';
    }

    serial_monitor_send(payload, len);
    log_tx_text(text);
    /* 发送日志在发送页打开时也要立即出现在后面的监视器里。 */
    s_term_pending = true;
    /* 发送后保持发送页和键盘，清空输入框以便继续发送；点监视器区域才退出。 */
    lv_textarea_set_text(s_send_ta, "");
    lv_textarea_set_cursor_pos(s_send_ta, 0);
}

/**
 * COMPOSE：发送模式。
 *
 * 顶部 220 px 保持透明，露出串口监视器；下面只有：
 *   左侧文本框，右侧“取消”和“发送”按钮；
 *   屏幕下半部分为 1280x360 键盘。
 * 行尾设置已移到设置页；键盘自带的 OK 键会被隐藏。
 */
static void compose_event_cb(lv_event_t *e)
{
    (void)e;
    if (s_modal) {
        lv_obj_move_foreground(s_modal);
        return;
    }

    /* 终端只显示键盘上方这一段，并滚到最新一行。 */
    s_follow_bottom = true;
    set_terminal_compose_view(true);
    refresh_terminal(true);
    s_term_pending = false;

    s_modal = lv_obj_create(lv_scr_act());
    lv_obj_remove_style_all(s_modal);
    lv_obj_set_size(s_modal, UI_W, UI_H);
    lv_obj_set_pos(s_modal, 0, 0);
    /* 顶部保持透明，让监视器文字露出来。 */
    lv_obj_set_style_bg_opa(s_modal, LV_OPA_TRANSP, 0);
    lv_obj_add_flag(s_modal, LV_OBJ_FLAG_CLICKABLE);
    /* 全屏遮罩不能滚动，否则轻微拖动会把手势/点击吃掉。 */
    lv_obj_clear_flag(s_modal, LV_OBJ_FLAG_SCROLLABLE);

    /* 顶部没有子对象，点遮罩空白处就是监视器区域：直接退出。 */
    lv_obj_add_event_cb(s_modal, modal_close_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *sheet = lv_obj_create(s_modal);
    lv_obj_remove_style_all(sheet);
    lv_obj_set_pos(sheet, 0, SEND_SHEET_Y);
    lv_obj_set_size(sheet, 1280, UI_H - SEND_SHEET_Y);
    lv_obj_set_style_bg_color(sheet, lv_color_hex(0x070D12), 0);
    lv_obj_set_style_bg_opa(sheet, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(sheet, COL_BORDER, 0);
    lv_obj_set_style_border_width(sheet, 1, 0);
    lv_obj_set_style_border_side(sheet, LV_BORDER_SIDE_TOP, 0);
    lv_obj_clear_flag(sheet, LV_OBJ_FLAG_SCROLLABLE);

    /* 文本框内嵌在键盘面板顶部，由面板包住，不再突出到监视器区域。 */
    s_send_ta = lv_textarea_create(sheet);
    /* 单行输入：回车不插入换行。 */
    lv_textarea_set_one_line(s_send_ta, true);
    lv_obj_set_pos(s_send_ta, 20, 6);
    lv_obj_set_size(s_send_ta, 1240, 42);
    lv_textarea_set_max_length(s_send_ta, 240);
    lv_textarea_set_placeholder_text(s_send_ta, "输入要发送的内容...");
    lv_obj_set_style_bg_color(s_send_ta, lv_color_hex(0x05090D), 0);
    lv_obj_set_style_bg_opa(s_send_ta, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_send_ta, lv_color_hex(0x2A3E4E), 0);
    lv_obj_set_style_border_width(s_send_ta, 1, 0);
    lv_obj_set_style_radius(s_send_ta, 8, 0);
    lv_obj_set_style_pad_all(s_send_ta, 8, 0);
    /* 不再加阴影，避免视觉上又“突出”到键盘面板外。 */
    lv_obj_set_style_shadow_width(s_send_ta, 0, 0);
    lv_obj_set_style_text_color(s_send_ta, COL_TEXT, 0);
    lv_obj_set_style_text_font(s_send_ta, &lv_font_zh_20, 0);
    lv_obj_set_style_text_color(s_send_ta, lv_color_hex(0x63788A), LV_PART_TEXTAREA_PLACEHOLDER);
    lv_obj_set_style_border_color(s_send_ta, COL_ACCENT, LV_STATE_FOCUSED);
    /* 光标默认可能是透明/不闪的，这里明确设置可见并启动闪烁。 */
    lv_obj_set_style_bg_color(s_send_ta, COL_ACCENT, LV_PART_CURSOR);
    lv_obj_set_style_bg_opa(s_send_ta, LV_OPA_COVER, LV_PART_CURSOR);
    lv_obj_set_style_width(s_send_ta, 2, LV_PART_CURSOR);
    lv_obj_set_style_anim_time(s_send_ta, 500, LV_PART_CURSOR);

    lv_obj_t *kb = lv_keyboard_create(sheet);
    /* keyboard 构造函数会 align 到父对象底部；清掉后固定到下半屏。 */
    lv_obj_set_align(kb, LV_ALIGN_DEFAULT);
    lv_obj_set_pos(kb, 0, 48);
    lv_obj_set_size(kb, 1280, 360);
    lv_keyboard_set_textarea(kb, s_send_ta);
    lv_keyboard_set_mode(kb, LV_KEYBOARD_MODE_TEXT_LOWER);
    /* 文本框获得焦点，光标才会闪烁。 */
    lv_obj_add_state(s_send_ta, LV_STATE_FOCUSED);
    lv_event_send(s_send_ta, LV_EVENT_FOCUSED, NULL);
    style_keyboard(kb);

    /*
     * 读取键盘 OK 键的真实按钮区域，发送按钮严格覆盖同一格，
     * 避免用估算坐标时左侧压到相邻方向键。
     */
    lv_obj_t *send = NULL;
    lv_btnmatrix_t *btnm = (lv_btnmatrix_t *)kb;
    for (uint16_t i = 0; i < btnm->btn_cnt; ++i) {
        const char *txt = lv_btnmatrix_get_btn_text(kb, i);
        if (txt != NULL && strcmp(txt, LV_SYMBOL_OK) == 0) {
            lv_area_t *a = &btnm->button_areas[i];
            send = make_button(sheet, "发送",
                               a->x1, 48 + a->y1,
                               lv_area_get_width(a), lv_area_get_height(a), false);
            break;
        }
    }
    if (send == NULL) {
        /* 极端情况下退回估算位置。 */
        send = make_button(sheet, "发送", 1097, 48 + 270, 183, 90, false);
    }
    /* 发送键与普通键盘按键同色，不再用强调色。 */
    lv_obj_set_style_bg_color(send, lv_color_hex(0x172632), 0);
    lv_obj_set_style_border_width(send, 0, 0);
    lv_obj_set_style_radius(send, 8, 0);
    lv_obj_set_style_text_font(lv_obj_get_child(send, 0), &lv_font_zh_20, 0);
    lv_obj_set_style_text_color(lv_obj_get_child(send, 0), COL_TEXT, 0);
    lv_obj_add_event_cb(send, send_action_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_move_foreground(send);
}

static void wifi_textarea_style(lv_obj_t *ta)
{
    lv_obj_set_style_bg_color(ta, lv_color_hex(0x0E1A22), 0);
    lv_obj_set_style_bg_opa(ta, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(ta, lv_color_hex(0x243746), 0);
    lv_obj_set_style_border_color(ta, lv_color_hex(0x2C4050), LV_STATE_FOCUSED);
    lv_obj_set_style_border_width(ta, 1, 0);
    lv_obj_set_style_border_width(ta, 2, LV_STATE_FOCUSED);
    lv_obj_set_style_radius(ta, 8, 0);
    lv_obj_set_style_text_color(ta, COL_TEXT, 0);
    lv_obj_set_style_text_font(ta, &lv_font_zh_20, 0);
    lv_obj_set_style_pad_left(ta, 14, 0);
    lv_obj_set_style_pad_right(ta, 14, 0);
    lv_obj_set_style_pad_top(ta, 9, 0);
    lv_obj_set_style_pad_bottom(ta, 8, 0);
}

static void wifi_modal_close(void)
{
    if (s_wifi_modal == NULL) {
        return;
    }
    lv_obj_t *modal = s_wifi_modal;
    s_wifi_modal = NULL;
    s_wifi_kb = NULL;
    s_wifi_ssid_ta = NULL;
    s_wifi_pass_ta = NULL;
    s_wifi_pass_btn = NULL;
    s_wifi_pass_visible = false;
    s_wifi_modal_status = NULL;
    lv_obj_add_flag(modal, LV_OBJ_FLAG_HIDDEN);
    lv_obj_del_async(modal);
}

static void wifi_modal_cancel_cb(lv_event_t *e)
{
    (void)e;
    wifi_ui_turn_off();
    wifi_modal_close();
}

static void wifi_modal_connect_cb(lv_event_t *e)
{
    (void)e;
    if (s_wifi_ssid_ta == NULL || s_wifi_pass_ta == NULL) {
        return;
    }
    const char *ssid = lv_textarea_get_text(s_wifi_ssid_ta);
    const char *pass = lv_textarea_get_text(s_wifi_pass_ta);
    if (ssid == NULL || ssid[0] == '\0') {
        if (s_wifi_modal_status != NULL) {
            lv_label_set_text(s_wifi_modal_status, "请输入 Wi-Fi 名称");
        }
        return;
    }
    esp_err_t err = wifi_manager_set_credentials(ssid, pass != NULL ? pass : "");
    if (err != ESP_OK) {
        if (s_wifi_modal_status != NULL) {
            char msg[64];
            snprintf(msg, sizeof(msg), "连接失败: %s", esp_err_to_name(err));
            lv_label_set_text(s_wifi_modal_status, msg);
        }
        return;
    }
    wifi_modal_close();
}

static void wifi_field_focus_cb(lv_event_t *e)
{
    lv_obj_t *ta = lv_event_get_target(e);
    if (s_wifi_kb != NULL) {
        lv_keyboard_set_textarea(s_wifi_kb, ta);
        lv_obj_add_state(ta, LV_STATE_FOCUSED);
        lv_event_send(ta, LV_EVENT_FOCUSED, NULL);
    }
}

static void wifi_pass_toggle_cb(lv_event_t *e)
{
    (void)e;
    if (s_wifi_pass_ta == NULL || s_wifi_pass_btn == NULL) {
        return;
    }
    s_wifi_pass_visible = !s_wifi_pass_visible;
    lv_textarea_set_password_mode(s_wifi_pass_ta, !s_wifi_pass_visible);
    lv_label_set_text(lv_obj_get_child(s_wifi_pass_btn, 0),
                      s_wifi_pass_visible ? "隐藏密码" : "显示密码");
}

/**
 * Wi-Fi 配置弹窗：SSID/密码文本框 + 屏幕键盘 + 连接/取消。
 * 凭据由 wifi_manager 保存到 NVS，之后上电自动连接并由 SNTP 校准 RTC。
 */
static void wifi_modal_open(void)
{
    if (!wifi_manager_is_enabled()) {
        return;
    }
    if (s_wifi_modal != NULL) {
        lv_obj_move_foreground(s_wifi_modal);
        return;
    }

    s_wifi_modal = lv_obj_create(lv_scr_act());
    lv_obj_remove_style_all(s_wifi_modal);
    lv_obj_set_size(s_wifi_modal, UI_W, UI_H);
    lv_obj_set_pos(s_wifi_modal, 0, 0);
    lv_obj_set_style_bg_color(s_wifi_modal, COL_TERM_BG, 0);
    lv_obj_set_style_bg_opa(s_wifi_modal, LV_OPA_COVER, 0);
    lv_obj_add_flag(s_wifi_modal, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(s_wifi_modal, LV_OBJ_FLAG_SCROLLABLE);

    make_label(s_wifi_modal, "网络设置", &lv_font_zh_20, COL_TEXT, 40, 20);
    make_label(s_wifi_modal, "名称", &lv_font_zh_16, COL_MUTED, 40, 62);
    s_wifi_ssid_ta = lv_textarea_create(s_wifi_modal);
    lv_textarea_set_one_line(s_wifi_ssid_ta, true);
    lv_textarea_set_max_length(s_wifi_ssid_ta, 32);
    lv_textarea_set_placeholder_text(s_wifi_ssid_ta, "输入 Wi-Fi 名称");
    wifi_textarea_style(s_wifi_ssid_ta);
    lv_obj_set_pos(s_wifi_ssid_ta, 40, 88);
    lv_obj_set_size(s_wifi_ssid_ta, 1200, 50);
    lv_obj_add_event_cb(s_wifi_ssid_ta, wifi_field_focus_cb, LV_EVENT_CLICKED, NULL);

    make_label(s_wifi_modal, "密码", &lv_font_zh_16, COL_MUTED, 40, 152);
    s_wifi_pass_ta = lv_textarea_create(s_wifi_modal);
    lv_textarea_set_one_line(s_wifi_pass_ta, true);
    lv_textarea_set_max_length(s_wifi_pass_ta, 64);
    lv_textarea_set_password_mode(s_wifi_pass_ta, true);
    lv_textarea_set_placeholder_text(s_wifi_pass_ta, "输入密码");
    wifi_textarea_style(s_wifi_pass_ta);
    s_wifi_pass_visible = false;
    lv_obj_set_pos(s_wifi_pass_ta, 40, 178);
    lv_obj_set_size(s_wifi_pass_ta, 1080, 50);
    lv_obj_add_event_cb(s_wifi_pass_ta, wifi_field_focus_cb, LV_EVENT_CLICKED, NULL);
    s_wifi_pass_btn = make_button(s_wifi_modal, "显示密码", 1138, 178, 100, 50, false);
    lv_obj_add_event_cb(s_wifi_pass_btn, wifi_pass_toggle_cb, LV_EVENT_CLICKED, NULL);

    char ssid[33] = {0};
    char pass[65] = {0};
    if (wifi_manager_get_credentials(ssid, sizeof(ssid), pass, sizeof(pass))) {
        lv_textarea_set_text(s_wifi_ssid_ta, ssid);
        lv_textarea_set_text(s_wifi_pass_ta, pass);
    }

    s_wifi_modal_status = make_label(s_wifi_modal, "输入名称和密码后点“连接”",
                                     &lv_font_zh_16, COL_MUTED, 40, 238);

    lv_obj_t *connect = make_button(s_wifi_modal, "连接", 40, 282, 170, 50, true);
    lv_obj_add_event_cb(connect, wifi_modal_connect_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *cancel = make_button(s_wifi_modal, "取消", 230, 282, 170, 50, false);
    lv_obj_add_event_cb(cancel, wifi_modal_cancel_cb, LV_EVENT_CLICKED, NULL);

    s_wifi_kb = lv_keyboard_create(s_wifi_modal);
    lv_obj_set_align(s_wifi_kb, LV_ALIGN_DEFAULT);
    lv_obj_set_pos(s_wifi_kb, 0, 360);
    lv_obj_set_size(s_wifi_kb, UI_W, 360);
    lv_keyboard_set_mode(s_wifi_kb, LV_KEYBOARD_MODE_TEXT_LOWER);
    lv_keyboard_set_textarea(s_wifi_kb, s_wifi_ssid_ta);
    lv_obj_add_state(s_wifi_ssid_ta, LV_STATE_FOCUSED);
    lv_event_send(s_wifi_ssid_ta, LV_EVENT_FOCUSED, NULL);
    style_keyboard(s_wifi_kb);
    lv_obj_move_foreground(connect);
    lv_obj_move_foreground(cancel);
}

/**
 * 显示设置页。右滑（手指从左向右）时新页面从左侧进入。
 * 弹窗打开时忽略手势/按钮，避免设置页盖住输入状态。
 */
static void show_settings(void)
{
    if (s_modal != NULL || s_wifi_modal != NULL || s_settings_scr == NULL) {
        return;
    }
    /* 直接切页，不做滑动过渡动画。 */
    lv_scr_load(s_settings_scr);
}

/* 返回监视器页；左滑（手指从右向左）时新页面从右侧进入。 */
static void show_monitor(void)
{
    if (s_modal != NULL || s_wifi_modal != NULL || s_monitor_scr == NULL) {
        return;
    }
    /* 直接切页，不做滑动过渡动画。 */
    lv_scr_load(s_monitor_scr);
    /* 设置页期间跳过了终端刷新，返回时补一次最新快照。 */
    refresh_terminal(true);
    s_term_pending = false;
}

static void show_monitor_cb(lv_event_t *e)
{
    (void)e;
    show_monitor();
}

/**
 * LVGL 手势检测：LV_DIR_RIGHT 表示手指从左向右滑。
 * 只在监视器页响应右滑进入设置；设置页只能通过顶栏“返回”按钮退出。
 */
static void monitor_gesture_cb(lv_event_t *e)
{
    (void)e;
    if (s_modal != NULL || s_wifi_modal != NULL) {
        return;
    }
    lv_indev_t *indev = lv_indev_get_act();
    if (indev != NULL && lv_indev_get_gesture_dir(indev) == LV_DIR_RIGHT) {
        show_settings();
    }
}

/**
 * 递归给所有子对象加 GESTURE_BUBBLE。
 *
 * 这样从终端文本、卡片、标签上开始滑动时，事件都会冒泡到 screen，
 * 由监视器 screen 上的 monitor_gesture_cb 统一处理。
 * 注意 screen 自己不能加这个标志，否则它会继续向 NULL 父对象冒泡而
 * 导致事件不再发送给 screen。
 */
static void enable_gesture_bubble(lv_obj_t *obj)
{
    uint32_t count = lv_obj_get_child_cnt(obj);
    for (uint32_t i = 0; i < count; ++i) {
        lv_obj_t *child = lv_obj_get_child(obj, i);
        lv_obj_add_flag(child, LV_OBJ_FLAG_GESTURE_BUBBLE);
        enable_gesture_bubble(child);
    }
}

/**
 * 创建完整界面并注册事件。
 *
 * 开机只加载全屏监视器页；设置页先创建但保持隐藏。
 * 顺序：样式 -> 监视器页 -> 设置页 -> 事件/手势 -> 快照缓冲 -> 启动日志。
 * 此时 LVGL 显示驱动已由 board_lvgl_init() 注册，屏幕是 1280x720 逻辑坐标。
 */
void ui_init(void)
{
    styles_init();

    s_monitor_scr = make_screen();
    terminal_create(s_monitor_scr);
    monitor_hud_create(s_monitor_scr);

    s_settings_scr = make_screen();
    settings_screen_create();

    /* 监视器整页右滑进设置；设置页不响应翻页手势，只使用顶栏返回按钮。 */
    lv_obj_add_event_cb(s_monitor_scr, monitor_gesture_cb, LV_EVENT_GESTURE, NULL);
    enable_gesture_bubble(s_monitor_scr);

    lv_scr_load(s_monitor_scr);

    lv_obj_add_event_cb(s_serial_btn, serial_toggle_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(s_clear_btn, clear_event_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(s_settings_clear_btn, clear_event_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(s_compose_btn, compose_event_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(s_baud_dd, baud_event_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(s_frame_dd, frame_event_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(s_ts_sw, switch_timestamp_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(s_scroll_sw, switch_scroll_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(s_hex_sw, switch_hex_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(s_font_dd, terminal_font_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(s_color_dd, terminal_color_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(s_brightness_slider, brightness_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(s_hud_sw, switch_hud_cb, LV_EVENT_VALUE_CHANGED, NULL);

    s_term_cap = TERM_CAP;
    s_term_text = heap_caps_malloc(s_term_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_term_text == NULL) {
        s_term_text = heap_caps_malloc(s_term_cap, MALLOC_CAP_8BIT);
    }
    if (s_term_text != NULL) {
        s_term_text[0] = '\0';
    }

    serial_monitor_log("TAB5 串口监视器  //  UART1");
    serial_monitor_log("接收 GPIO53   发送 GPIO54   3.3V TTL");
    serial_monitor_log("115200 8N1  |  就绪");
    serial_monitor_log("等待数据...");
    refresh_terminal(true);

    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    s_last_refresh_ms = now;
    s_last_stats_ms = now;
    update_stats();
    update_serial_button();
    update_status_bar();
    s_last_line_version = serial_monitor_get_line_version();
}

/**
 * 每轮 LVGL 主循环调用。
 *
 * 刷新策略：
 *   - 串口有新数据时最多每 150 ms 重建一次终端文本，避免每字节重排 label；
 *   - 发送页打开时仍刷新终端，让顶部露出的监视器持续更新；
 *   - 统计 250 ms 更新一次。
 */
void ui_update(void)
{
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    /* 解析由 core0 的 uart_parse 任务完成，UI 只比较行版本号。 */
    uint32_t version = serial_monitor_get_line_version();
    if (version != s_last_line_version) {
        s_last_line_version = version;
        s_term_pending = true;
    }

    if (lv_scr_act() == s_monitor_scr && !serial_monitor_is_paused() &&
        s_term_pending && (now - s_last_refresh_ms) >= 150) {
        refresh_terminal(false);
        s_last_refresh_ms = now;
        s_term_pending = false;
    }

    if ((now - s_last_stats_ms) >= 250) {
        update_stats();
        s_last_stats_ms = now;
    }
}
