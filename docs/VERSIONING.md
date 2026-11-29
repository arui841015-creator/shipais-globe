# 版本号规则

## 唯一真相源

| 位置 | 用途 | 谁读 |
|---|---|---|
| `version.txt` | **唯一可改的地方** | ESP-IDF `project()` → `esp_app_desc.version`；`gen_app_info.py` → 关于页；`relay/server.js` → `/health.appVersion` |
| `app_meta.json` → `version` | 平台发布元信息 | 打包/发布脚本 |

改版本号**只改 `version.txt`**（可用 `python tools/bump_version.py --set A.B.C`），
然后重新编译；不重编的话镜像里还是旧值。
`app_meta.json` 在发布前由发布流程同步成同一值。

## 编号规则（语义化）

`MAJOR.MINOR.PATCH`

| 段 | 什么时候 +1 | 例子 |
|---|---|---|
| MAJOR | 二进制协议不兼容、分区表/存储布局变更、需要重新配网或重刷全量镜像 | 船位协议头字段重排 |
| MINOR | 新增对用户可见的能力 | 五档缩放、簇计数、点选浮窗 |
| PATCH | 修缺陷、调参数、只改文档/脚本 | 双击失灵修复、去重参数调整 |

`bump_version.py` 的进位规则：末位满 99 进中位（`1.0.99` → `1.1.0`），中位满 99 进主位。
**不要手写 `1.0.100`。**

## 发布纪律

1. 源码有任何改动 → 重新编译 → 版本号按上表 +1（改文档/脚本不涉及固件时可不动）；
2. `git commit` 后打 **附注标签**：`git tag -a v1.0.0 -m "..."`，标签名与 `version.txt` 一致；
3. 固件、中继、文档三者版本必须一致 —— `/health.appVersion` 是自检点：
   `python tools/relay_svc.py status` 打印的版本应等于 `cat version.txt`。

## 历史

| 版本 | 日期 | 要点 |
|---|---|---|
| 1.0.0 | 2026-11-29 | 首个正式版：球面船位 + 五档缩放 + 簇聚合 + 离线兜底 + 中继常驻 |
