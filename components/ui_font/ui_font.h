/**
 * @file ui_font.h
 * @brief 项目自带的中文点阵字体和串口终端多字号字体。
 *
 * 由 tools/gen_ui_font.py 从 Noto Sans SC 生成：
 *   - 16/20 px 界面子集（8bpp）；
 *   - 16/20/24 px 完整常用中文终端字体（4bpp）。
 */
#pragma once

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 16 px：侧栏标签、按钮、状态栏。 */
extern const lv_font_t lv_font_zh_16;

/** 20 px：终端、帮助文本、发送弹窗标题。 */
extern const lv_font_t lv_font_zh_20;

/** 16 px 完整常用中文字体：串口终端小字号。 */
extern const lv_font_t lv_font_zh_16_full;

/** 20 px 完整常用中文字体：串口收到的 UTF-8 中文日志（默认字号）。 */
extern const lv_font_t lv_font_zh_20_full;

/** 24 px 完整常用中文字体：串口终端大字号。 */
extern const lv_font_t lv_font_zh_24_full;

#ifdef __cplusplus
}
#endif
