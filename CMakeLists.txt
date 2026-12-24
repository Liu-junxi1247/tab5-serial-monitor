# M5Stack Tab5 便携串口监视器
# 目标芯片：ESP32-P4（Tab5 / ESP32-P4NRW32）
# 构建目录建议使用 build-p4，避免和旧工程的 build/ 缓存混用。
cmake_minimum_required(VERSION 3.16)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(tab5_serial_monitor)
