/**
 * @file ui.h
 * @brief LVGL 界面生命周期接口。
 *
 * ui_init() 和 ui_update() 都必须在同一个 LVGL 任务中调用；
 * 串口接收任务只写 StreamBuffer，不直接触碰 LVGL 对象。
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/** 创建顶栏、终端、右侧控制栏、状态栏，并注册所有控件事件。 */
void ui_init(void);

/** 处理串口数据、刷新终端和状态栏；在 LVGL 主循环每轮调用。 */
void ui_update(void);

#ifdef __cplusplus
}
#endif
