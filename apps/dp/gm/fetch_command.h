/**
 * @file fetch_command.h
 * @brief `dzdp_gm fetch` 子命令入口（#819）
 *
 * 编排：参数解析 → 读提供商配置 → 打开 / 建暂存批次 → 两趟取数 → 字段映射 →
 * 暂存行事务写入 → 批次置就绪；失败时把分类写进批次 `failure_json` 并返回文档化退出码。
 *
 * 结果输出契约（给 #821 的 REST 层 spawn 解析用）：成功时 **stdout 单行 JSON**（`batch_id` /
 * `status` / `staged_rows` / 计数与耗时），诊断与警告一律走 stderr。失败时 stdout 无输出、
 * stderr 有 `error: prose | k=v` 行，退出码取值见
 * `libs/marketstore/include/dztrader/marketstore/import_cli_exit_codes.h`（`provider_error.h`
 * 是别名）。
 */
#ifndef DZTRADER_DP_GM_FETCH_COMMAND_H_
#define DZTRADER_DP_GM_FETCH_COMMAND_H_

#include <filesystem>
#include <string_view>
#include <vector>

namespace dztrader::dp::gm {

/// 执行 `fetch`（`args` = `argv[2..]`，不含子命令本身）。
///
/// `DZTRADER_HOME` 的合法性由 `main` 的守卫先行校验（未设 / 非绝对路径 / 非目录直接拒绝），
/// 本函数经 `paths::*()` 读同一份环境变量拿 `configs/` 与 `db/platform.db`——路径布局只有
/// `libs/core/path.h` 一份真相源，这里不另拼。
///
/// @return 文档化退出码（`provider_error.h` 的 `kExit*` 别名表，取值源在 `libs/marketstore`）
int run_fetch(const std::vector<std::string_view>& args);

}  // namespace dztrader::dp::gm

#endif  // DZTRADER_DP_GM_FETCH_COMMAND_H_
