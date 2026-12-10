# 圆屏开发板固件 —— ESP32-S3 + ST77916 QSPI + LVGL
#
# 工程名决定固件产物名：编译后得到 build*/BD_EBADGE.bin（烧到 0x10000）。
# EBADGE = Electronic Badge（电子徽章）—— 与产品名「圆屏开发板」一致。
cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(SHIPAIS)
