# main/ —— 应用层（二次开发主要在这里）
#
# 平台层（屏 / 触摸 / 音频 / LVGL 移植 / 应用框架 / 字体）是独立组件：
#   components/sdgoods_board/
# 应用层通过 REQUIRES sdgoods_board 使用它，一行 #include "sdgoods_board.h" 即可。

idf_component_register(
    SRCS
        "main.c"

        # --- 应用层小工具（不注册成「应用」，只被 main.c / 页面调用）---
        # app_data_store：持久化数据的参考实现（appdata 优先，拿不到退 NVS）
        "app_data_store.c"

        # --- 应用注册表（新增应用要在这里接线） ---
        "apps/apps_registry.c"

        # --- 应用骨架（开发者二次开发模板，始终编译以便参考） ---
        "apps/app_template.c"

        # --- shipais 应用（本工程唯一应用：开机直入） ---
        "apps/ui_shipais.c"

        # --- shipais 球面光栅化（纯计算，不碰 LVGL 对象） ---
        "apps/shipais_globe.c"

        # --- 配网页（移植自 VibecodingPet 派工工程，界面复用平台 sdgoods_wifi.h） ---
        "apps/ui_wifi_page.c"

        # --- 设备端数据链路：中继发现 + /ships 二进制 + /vessel 档案 ---
        "apps/shipais_net.c"

        # --- 串口调试命令（覆盖平台弱符号，合成手势 / 串口配网） ---
        "apps/shipais_dbg.c"

    INCLUDE_DIRS
        "apps"                  # 让 #include "ui_xxx.h" 直接可用
        "."                     # 让 #include "app_data_store.h" 直接可用

    # ---- 地理素材：直接映射进 flash，运行期零 RAM 拷贝 ----
    # 生成器 tools/gen_geo_assets.py；校验 `python tools/gen_geo_assets.py --check`。
    # 符号名形如 _binary_geo_mask_bin_start（见 shipais_globe.c 的 asm 声明）。
    EMBED_FILES
        "assets/geo_mask.bin"   # 2048x1024 1bpp 陆地掩膜，262144 B
        "assets/noise.bin"      # 64x64 8bpp 可平铺噪声，4096 B

    REQUIRES
        sdgoods_board
        sdgoods_launcher
        esp_http_client
        json
        bt
        driver
        esp_event
        esp_netif
        esp_timer
        esp_wifi
        freertos
        hal
        heap
        log
        lvgl
        nvs_flash
)

# ---- 球面光栅化单独提到 -O2 ----
# 全局是 -Os（省体积），但这个逐像素循环对代码质量极敏感：
# -Os 下浮点寄存器分配保守、热点小函数不被内联，实测比 -O2 慢一倍以上。
set_source_files_properties(apps/shipais_globe.c PROPERTIES COMPILE_OPTIONS "-O2")

# ---- 自动编译版本号 (MMDDHHMM)，每次编译刷新 ----
# 生成 build_version.h 到组件构建目录，并让组件库在编译前依赖它，
# 同时把构建目录加入头文件搜索路径，使 apps/ui_home.c 能 #include "build_version.h"。
set(_bv_dir ${CMAKE_CURRENT_BINARY_DIR})
add_custom_target(gen_build_version ALL
    COMMAND ${CMAKE_COMMAND}
        -D BIN_DIR=${_bv_dir}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/gen_build_version.cmake
    BYPRODUCTS ${_bv_dir}/build_version.h
    COMMENT "Generating build version stamp (MMDDHHMM)"
)
add_dependencies(${COMPONENT_LIB} gen_build_version)
target_include_directories(${COMPONENT_LIB} PRIVATE ${_bv_dir})

# ---- 应用第三方组件补丁（LVGL 的 GIF canvas 走 PSRAM 等）----
# managed_components/ 不入库、由组件管理器下载，所以补丁放在 main/patches/ 随源码提交，
# 每次 configure 幂等地覆盖过去 —— 保证「clone 后直接编译」得到与发布版一致的固件。
# 详见 main/patches/README.md。该步失败会让 configure 直接报错（有意为之）。
idf_build_get_property(_patch_python PYTHON)
execute_process(
    COMMAND ${_patch_python} ${CMAKE_CURRENT_SOURCE_DIR}/patches/apply_lvgl_patches.py
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/..
    RESULT_VARIABLE _lvgl_patch_rc
    OUTPUT_VARIABLE _lvgl_patch_out
    ERROR_VARIABLE  _lvgl_patch_err
)
if(_lvgl_patch_out)
    message(STATUS "${_lvgl_patch_out}")
endif()
if(NOT _lvgl_patch_rc EQUAL 0)
    message(FATAL_ERROR "LVGL 补丁应用失败: ${_lvgl_patch_err}")
endif()
