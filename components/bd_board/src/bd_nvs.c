/*
 * 平台层（板级支持包 BSP）
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * 以 Apache-2.0 发布：可自由商用、可闭源分发，需携带 LICENSE 与 NOTICE。
 */

/* NVS 保障实现。契约与理由见 bd_nvs.h。 */

#include "bd_nvs.h"

#include "esp_log.h"
#include "nvs_flash.h"

static const char *TAG = "sdg_nvs";

static bool s_inited = false;

void bd_nvs_ensure(void)
{
    if (s_inited) {
        return;                     /* 本进程内已成功过一次，后续直接短路 */
    }

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        /* 只有这两种情况才擦除重建（IDF 官方的标准恢复路径）。⚠️ 会清空整个 nvs 分区，
         * 因此先打 WARN —— 里面还存着槽清单（BD_SLOTS_NVS_NS），清掉后启动器
         * 需要重新扫描 ota_N 的 esp_app_desc_t 才能恢复「装了哪些 app」。 */
        ESP_LOGW(TAG, "nvs_flash_init -> %s; erasing whole NVS and retrying "
                      "(slot manifest will be re-scanned from flash)",
                 esp_err_to_name(err));
        nvs_flash_erase();
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_flash_init failed: %s (settings will not persist)",
                 esp_err_to_name(err));
        return;                     /* 不置位：下次调用再试，避免一次失败永久放弃 */
    }
    s_inited = true;
}
