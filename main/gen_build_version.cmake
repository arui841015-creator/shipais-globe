# 自动生成编译版本号头文件 (格式 MMDDHHMM, 例如 09110532)
# 由 main/CMakeLists.txt 在每次编译时调用，确保刷机后能看到最新编译时间。
cmake_minimum_required(VERSION 3.16)

if(NOT DEFINED BIN_DIR)
    set(BIN_DIR ${CMAKE_CURRENT_BINARY_DIR})
endif()

# %m=月份 %d=日 %H=时(24h) %M=分
string(TIMESTAMP BUILD_VERSION "%m%d%H%M")

set(_out "${BIN_DIR}/build_version.h")
file(WRITE "${_out}"
"#pragma once\n"
"/* 本文件由 gen_build_version.cmake 自动生成，请勿手动编辑。\n"
"   版本号为编译时间 MMDDHHMM，每次编译自动刷新。 */\n"
"#define BUILD_VERSION_STR \"${BUILD_VERSION}\"\n"
"\n"
"/* ---- 固件标识：启动横幅的「身份证」 ----\n"
"   只走串口日志（app_main 里那几行 ESP_LOGI），**不上屏**，\n"
"   因此不受字体子集限制，中文可自由改。 */\n"
"#define BD_PROGRAM       \"SHIPAIS\"\n"
"#define BD_PLATFORM      \"ESP32-S3 / 360x360 round LCD\"\n"
"#define BD_PRODUCT       \"圆屏船舶瞭望\"\n"
"#define BD_BRAND         \"SHIPAIS\"\n"
"#define BD_VENDOR        \"AI李探长\"\n"
"#define BD_LICENSE_TAG   \"Apache-2.0\"\n"
"#define BD_LICENSE_TAG_EN \"Apache-2.0\"\n"
"#define BD_HOMEPAGE      \"github.com/arui841015-creator/shipais-globe\"\n"
"#define BD_CONTACT_EMAIL \"272745990@qq.com\"\n"
)

message(STATUS "build_version.h -> ${BUILD_VERSION}")
