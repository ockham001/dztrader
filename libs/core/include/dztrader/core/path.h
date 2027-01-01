#ifndef DZTRADER_CORE_PATH_H_
#define DZTRADER_CORE_PATH_H_

/**
 * @file path.h
 * @brief DZTRADER_HOME 目录布局
 */

#include <filesystem>

namespace dztrader::paths {

/**
 * @brief DZTRADER_HOME 根目录（缓存，线程安全）
 *
 * 优先读环境变量 DZTRADER_HOME——该值**必须是绝对路径**，相对值直接抛异常
 * （多进程布局下同样相对值会按各自 cwd 解析到不同目录，不猜基准目录）；
 * 未设置则回退到系统用户主目录下的 `.dztrader`。
 * 首次调用时自动创建所有子目录。
 *
 * @throws Exception DZTRADER_HOME 非空且为相对路径（dztrader::ErrorCode::InvalidParam）；
 *         目录创建失败（dztrader::ErrorCode::System）；无法确定系统用户主目录。
 */
const std::filesystem::path& home();

/**
 * @brief 配置文件目录（缓存，线程安全）
 */
const std::filesystem::path& configs();

/**
 * @brief 共享内存映射文件目录（缓存，线程安全）
 */
const std::filesystem::path& shm();

/**
 * @brief 日志文件目录（缓存，线程安全）
 */
const std::filesystem::path& logs();

/**
 * @brief 缓存数据目录（缓存，线程安全）
 */
const std::filesystem::path& cache();

/**
 * @brief 策略程序目录（缓存，线程安全）
 */
const std::filesystem::path& strategies();

/**
 * @brief 数据库文件目录（缓存，线程安全）
 */
const std::filesystem::path& db();

/**
 * @brief 交易库文件 (db/trade.db; 所有 td 网关共写、master 建库/重建; ADR 0041)
 */
const std::filesystem::path& trade_db();

/**
 * @brief 平台库文件 (db/platform.db; 用户/安全/行情源配置)
 */
const std::filesystem::path& platform_db();

/**
 * @brief 行情库文件 (db/market.db; 合约字典 + 交易小节/集合竞价元数据; ADR 0073)
 *
 * 与 `trade_db()` / `platform_db()` 同级的独立库文件。行情元数据与账户交易数据
 * 物理分离（ADR 0073 决策 1/2），只有 master 在启动期建库与改名重建（决策 4）。
 */
const std::filesystem::path& market_db();

/**
 * @brief 策略库文件 (db/strategy.db; 主进程唯一写者、dzweb 只读查询; ADR 0090 决策 4)
 *
 * 与 `trade_db()` / `platform_db()` / `market_db()` 同级的独立库文件。主进程启动期
 * 先于 SHM 与子进程建库/重建；dzweb 只读查询且不重建。
 */
const std::filesystem::path& strategy_db();

/**
 * @brief 清空全部路径缓存（仅测试使用）
 *
 * 测试 fixture 在修改 `DZTRADER_HOME` 后调用一次，使后续 `paths::*`
 * 按新环境重新解析。产品代码不得调用。
 *
 * @warning 调用后此前取得的路径引用全部失效，调用方不得跨重置持有引用。
 */
void reset_for_test();

}  // namespace dztrader::paths

#endif /* DZTRADER_CORE_PATH_H_ */
