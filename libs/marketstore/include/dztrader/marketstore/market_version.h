/**
 * @file market_version.h
 * @brief 行情库合约表内容令牌（`preview.market_version`；《帧契约：rest》§2.12.3 / §2.12.4）
 *
 * 「数据管理」的第三方导入子页（`/data/import`）是**先预览、再提交**的两步操作：提交时必须证明「用户看过的
 * 预览」与「即将被改的库」是同一份内容，否则就是在过期预览上盲改库。本函数给出这个证明
 * 所需的**不透明令牌**——预览响应回传它，提交时原样带回，两侧各算一次、不相等即
 * `409 preview_stale`（确定失败、未写库；契约 rest §2.12.4）。
 *
 * ## 语义
 *
 * - 令牌是 `instruments` 表**内容**的确定性摘要：列清单从 `instruments_schema()` 机械生成
 *   （禁止手写 15 列，否则将来加列时令牌会静默漏掉新列），行按主键 `instrument_id` 排序，
 *   因此**跨进程 / 重启 / 换连接**对同一份内容必得同一个令牌；
 * - 任何改变内容的 INSERT / UPDATE / DELETE 都改变令牌；空表也有稳定令牌（不是空串）；
 * - `NULL` 与空串**必须区分**（补缺模式把空串当「可填」、把 NULL 也当「可填」，但两者在
 *   库里是不同的值，摘要不能把它们混成一个）；每列先喂类型标记再喂值文本；
 * - 文本喂哈希时用 4 字节小端长度前缀，保证相邻列 / 相邻值的边界不会被值内容伪造
 *   （例如某列值恰好长成本身含分隔符的字节序列）；
 * - 行数也参与摘要：空表与「有行但内容哈希恰为初始值」不靠巧合区分；
 * - **只读**：不写库、不开事务（预览路径可以在只读连接上调用，测试也按只读连接钉住这一点）。
 *
 * ## 形状与边界
 *
 * - 输出形状 `mv1-<16 位小写十六进制>`（FNV-1a 64）。前缀 `mv1-` 是**算法版本**：将来若改
 *   摘要算法（例如换长度前缀编码），必须换前缀，让旧令牌明确失效而不是静默误判为「同一个
 *   库」；
 * - 这是**不是安全哈希**：FNV-1a 64 无抗碰撞承诺，只用于「预览是否过期」这种自愈式判定
 *   （不匹配就重新预览），不用于鉴权 / 审计 / 签名；
 * - 令牌的不透明度由调用方遵守：外部只许原样回传、不许解析或自行拼造。
 *
 * @note 令牌算法只有这一份实现（#820 的 `dzdp_gm commit` 与 #821 的 REST 预览都调它），
 *       不要在调用方另算一遍——两侧算法一旦漂移，「相同内容算出不同令牌」会让提交永久
 *       报 `preview_stale`。
 */
#ifndef DZTRADER_MARKETSTORE_MARKET_VERSION_H_
#define DZTRADER_MARKETSTORE_MARKET_VERSION_H_

#include <string>

namespace SQLite {
class Database;
}  // namespace SQLite

namespace dztrader::marketstore {

/// 《帧契约：rest》§2.12.3 `preview.market_version`：行情库合约表内容令牌（不透明字符串）。
///
/// 列清单从 `instruments_schema()` 机械生成（禁止手写 15 列）；行按主键 `instrument_id`
/// 排序，跨进程 / 重启确定；NULL 与空串必须区分；REAL/INTEGER 用 SQLite 文本表示喂哈希；
/// FNV-1a 64，输出 `mv1-<16 位小写十六进制>` 形状；任何 INSERT/UPDATE/DELETE（内容变化）
/// 都改变令牌，空表也有稳定令牌；只读：不写库、不开事务；不是安全哈希，只用于「预览是否
/// 过期」。
///
/// @param market_db 已打开的行情库连接（只读连接即可；本函数不写库、不开事务）
/// @return 令牌字符串；调用方**不得**解析它，只许原样回传 / 比较
/// @throws SQLite::Exception 读取合约表失败（连接已关闭 / 表缺失 / SQL 错误）
[[nodiscard]] std::string market_version_token(SQLite::Database& market_db);

}  // namespace dztrader::marketstore

#endif  // DZTRADER_MARKETSTORE_MARKET_VERSION_H_
