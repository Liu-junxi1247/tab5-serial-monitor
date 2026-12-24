# LVGL 8.4 的 ESP-IDF 组件包装。
# 这里只保留 src 目录（demos/examples 未引入），由 main 组件按需链接。
file(GLOB_RECURSE LVGL_SOURCES "src/*.c")

idf_component_register(
    SRCS ${LVGL_SOURCES}
    INCLUDE_DIRS "." "src"
)

# 让 lv_conf_internal.h 优先找到本目录的 lv_conf.h（而不是全局同名文件）。
target_compile_definitions(${COMPONENT_LIB} PUBLIC LV_CONF_INCLUDE_SIMPLE)
