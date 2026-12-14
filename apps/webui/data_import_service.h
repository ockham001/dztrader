#ifndef DZTRADER_WEBUI_DATA_IMPORT_SERVICE_H_
#define DZTRADER_WEBUI_DATA_IMPORT_SERVICE_H_

/**
 * @file data_import_service.h
 * @brief 第三方导入的 REST 领域服务：批次生命周期、预览、提交 / 取消与 CLI 编排（#821）
 *
 * ## 站在哪些既有接缝上
 *
 * - **写入边界**（ADR 0082 决策 3）：dzweb 只写 `platform.db` 的批次头 / 状态；`market.db`
 *   的写库全在数据提供商工具 `dzdp_gm` 子进程里（提交 / 取消 / gc）。本服务把
 *   `dzdp_gm fetch|commit|discard|gc` 当**命令**调（`#816` 的 `ProcessRunner`，注入为
 *   {@link ImportCommandSubmitter}，单测用同步假实现替换），解析它的 stdout 单行 JSON 与
 *   退出码（#820 的对接契约）。
 * - **预览不 spawn**：契约 §2.12.3 要求每次读详情按当前库重算，两侧必须用**同一份**
 *   判定与令牌实现——`marketstore::plan_instrument_import()` + `market_version_token()`
 *   （#818 / #820 已收敛到 `libs/marketstore`）。进程内直接调，不解析任何 CLI 输出，
 *   因此预览与 CLI `commit --preview` 的计数 / 令牌不可能漂移。
 * - **状态机先于版本比对**（契约 §2.12.4）：提交前先按平台库状态判定（幂等 / 非法状态 /
 *   正在处理中），再重算库版本与请求令牌比对（`preview_stale`），最后才 spawn 应用。
 * - **属主判定先于状态机**（契约 §2.12「批次属主与可见性」，#838）：详情 / 提交 / 取消在
 *   读完批次头后立刻判 `created_by`，非属主（含 NULL 的 CLI / 遗留批次）一律 403
 *   `batch_not_owned`，不进入状态机、不重算预览、不核对「结果未确认」、不 spawn 子进程。
 *
 * ## 三种失败语义（契约 §2.12.4，本服务是唯一判定处）
 *
 * - **确定失败**：什么都没发生（400 / 404 / 409 preview_stale / 500 commit_rolled_back /
 *   503 不可用）——可以重试（视错误而定）；
 * - **结果未确认**：504 `commit_unconfirmed`（子进程超时 / 异常退出 / 退出码不可判）——
 *   **不得说成功、不得自动重试**；批次留在 `committing`，下一次详情读取会触发 gc 核对；
 * - **正在处理中**：409 `batch_busy`（`fetching` / `committing`）+ `poll_after_ms`——
 *   可轮询的标识，不得连续重发写请求。
 *
 * ## 线程与生命周期
 *
 * 生产路径上所有方法都跑在 drogon 单 IO 线程；方法本身**不阻塞**等待子进程：spawn 的
 * 结果经完成回调回到 IO 线程。服务对象由 `main` 持有并保证比 `ProcessRunner` 活得久
 * （`main` 在 `run()` 返回后先 `process_runner->stop()`、再让服务析构），完成回调里捕获的
 * 裸 `this` 因此安全；停机关闭路径的 `Canceled` 结果不进 HTTP 回调（连接已随进程退出）。
 */
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace dztrader::marketstore {
struct ImportBatchRow;
}  // namespace dztrader::marketstore

namespace dztrader::webui {

class DataImportStore;

/// 导入批次一组数量上限（契约 §2.12.3：`limit` 默认 20、上限 100，本服务夹取）。
inline constexpr int kImportBatchListDefaultLimit = 20;
inline constexpr int kImportBatchListMaxLimit = 100;

/// 取数子进程的 runner 超时：必须**大于** `dzdp_gm fetch` 自己的本地看门狗（默认 300 s，
/// `FetchOptions::kDefaultFetchTimeoutSeconds`），否则 runner 先杀进程会让批次停在
/// `fetching` 且没有失败分类。取 10 分钟（分钟级语义 + 留出映射 / 写暂存余量）。
inline constexpr std::chrono::milliseconds kImportFetchRunnerTimeout{600'000};

/// 控制类子进程（commit / discard / gc 核对）的 runner 超时：它们只有库操作，秒级完成；
/// 留 2 分钟兜住 15 s 写档等锁与 Windows 冷启动。
inline constexpr std::chrono::milliseconds kImportControlRunnerTimeout{120'000};

/// 详情读取时对「结果未确认」批次做一次核对（`dzdp_gm gc --committing-stale-seconds 0`）
/// 的超时；核对比提交轻，1 分钟足够。
inline constexpr std::chrono::milliseconds kImportReconcileRunnerTimeout{60'000};

/// 禁用品类及原因（契约 rest §2.12.1 的 `disabled_product_classes`）：`reason` 是英文短句、
/// 只陈述真实原因（本期不纳入 / 字典无对应值），前端原样展示、不自行推导。
struct DisabledProductClass {
    std::string id;      ///< 品类标识（`index` = 品类字典值；`concept` = 提供商侧短名）
    std::string reason;  ///< 展示原因（前端原样展示）
};

/// 数据提供商目录项（契约 §2.12.1 的 REST 投影；本服务只用其中的取值域做请求校验，
/// #822 的提供商配置端点复用同一份目录）。
struct ImportProvider {
    std::string id;    ///< 提供商标识（`gm`；也是 `dzdp_<id>` 后缀）
    std::string name;  ///< 展示名
    /// 可导入的**请求品类**（`futures` / `option` / `equity` / `fund` / `bond`；不含
    /// `etf` / `cb` / `repo` 这类行级细分，见契约 instrument §6）
    std::vector<std::string> product_classes;
    /// 禁用品类及原因（契约 §2.12.1；v1 = `index` + `concept`）
    std::vector<DisabledProductClass> disabled_product_classes;
    std::vector<std::string> exchanges;  ///< 可导入交易所（平台注册表 9 家，注册表派生）
    std::vector<std::string> scopes;     ///< `latest` / `trading_day`
    std::vector<std::string> modes;      ///< `fill_gaps` / `overwrite`
};

/// 编译期提供商目录（v1 只有掘金量化；契约 §2.12.1「v1 只有 gm」）。
[[nodiscard]] const std::vector<ImportProvider>& import_provider_catalog();

/// 按 id 查提供商（`nullptr` = 不在目录）。
[[nodiscard]] const ImportProvider* find_import_provider(std::string_view id);

/// 提供商配置状态（契约 rest §2.12.1 的三档，**服务端下发的事实**，前端不自行推导）：
/// - `Configured`：配置完整可用（token 与 endpoint 均非空，且配置属于该提供商）；
/// - `Unconfigured`：文件缺失 / 字段为空 / 配置不属于该条目（config 不投影）；
/// - `Corrupt`：配置文件读取（含缺失时的自愈落盘）或解析失败（**不**回落默认值，原因经
///   `config_error` 保留：配置文件路径 + 解析 / 字段类型错误说明，不含 token 明文）。
///
/// 字符串映射只在 `data_import_service.cpp` 的匿名命名空间实现一份（GET 投影与 PUT
/// 回读共用），头文件不暴露字面量。
enum class ImportProviderStatus : std::uint8_t {
    Configured,    ///< 配置完整可用
    Unconfigured,  ///< 尚无可用配置
    Corrupt,       ///< 配置损坏（读取 / 解析失败）
};

/// 端点业务结论 → HTTP 状态码映射的**唯一输入**（controller 负责映射，正文已按契约预构造）。
enum class ImportEndpointStatus : std::uint8_t {
    Ok,                    ///< 200
    Accepted,              ///< 202
    BadRequest,            ///< 400 `{"error":"bad request"}`（无 code）
    InvalidProvider,       ///< 400 `invalid_provider`（PUT 的 provider 不在目录）
    ProviderConfigFailed,  ///< 500 `provider_config_failed`（配置文件读 / 写失败）
    InvalidImportRequest,  ///< 400 `invalid_import_request`
    InvalidBatchState,     ///< 400 `invalid_batch_state`
    NotFound,              ///< 404 `batch_not_found`
    /// 403 `batch_not_owned`（契约 §2.12「批次属主与可见性」）：批次存在但属主不是当前用户
    /// （含 CLI / 遗留无属主批次）。判定先于状态机、版本比对、预览重算与「结果未确认」核对；
    /// 非属主拿不到批次状态 / 预览 / 失败分类，也不会触发子进程。
    NotOwned,
    ProviderNotConfigured,    ///< 409 `provider_not_configured`
    BatchBusy,                ///< 409 `batch_busy`（带 status + poll_after_ms）
    PreviewStale,             ///< 409 `preview_stale`
    ProviderSpawnFailed,      ///< 502 `provider_spawn_failed`（确定失败：子进程未跑起来）
    StagingUnavailable,       ///< 503 `staging_unavailable`（带 reason）
    StoreUnavailable,         ///< 503 `store_unavailable`（带 reason）
    CommitRolledBack,         ///< 500 `commit_rolled_back`（确定失败：合约表一行未改）
    CommitUnconfirmed,        ///< 504 `commit_unconfirmed`（结果未确认，**不得说成功**）
    CommitUnconfirmedNoExit,  ///< 500 `commit_unconfirmed`（子进程无退出码：非超时的不可判形态）
    DiscardFailed,            ///< 500 `discard_failed`（结果未确认：暂存是否清干净未知）
    InternalError,            ///< 500（服务端装配 / 编码错误，不是契约里的业务失败）
};

/// 一次端点调用的结果：`body` 恒为可直接回给客户端的 JSON（形状见契约 §2.12）。
struct ImportEndpointResult {
    ImportEndpointStatus status = ImportEndpointStatus::InternalError;
    nlohmann::json body = nlohmann::json::object();
};

/// 一次外部命令的启动参数。
struct ImportCommandSpec {
    std::vector<std::string> argv;  ///< argv[0] = `dzdp_gm` 绝对路径；原样交给 OS（不经 shell）
    std::chrono::milliseconds timeout{30'000};
};

/// 一次外部命令的结果（`#816` `ProcessRunner::Result` 的子集，服务只关心这四项）。
struct ImportCommandOutcome {
    /// 子进程结局（`Completed` 时 `exit_code` 有效）。
    enum class Kind : std::uint8_t {
        Completed,    ///< 正常退出
        TimedOut,     ///< 超时（runner 已终止进程）
        Canceled,     ///< 被 cancel / stop 终止（服务停机路径，不进 HTTP 回调）
        StartFailed,  ///< 命令不存在 / 不可执行 / 创建进程失败（进程未跑起来）
    };

    Kind kind = Kind::StartFailed;
    int exit_code = -1;
    std::string stdout_data;  ///< 成功时是单行 JSON（#819/#820 的输出纪律）
    std::string stderr_data;  ///< 诊断（`error: prose | k=v`）
    bool stdout_truncated = false;
};

/// 命令完成回调（每条命令至多调用一次；生产路径投递回 IO 线程）。
using ImportCommandCompletion = std::function<void(ImportCommandOutcome)>;

/// 命令提交器（生产 = `ProcessRunner::submit`，单测 = 同步假实现）。
/// @return 任务 id（> 0）；返回 0 = runner 已停止、不会回调
using ImportCommandSubmitter =
    std::function<std::uint64_t(ImportCommandSpec, ImportCommandCompletion)>;

/// 服务装配参数（生产从 `main` 注入；单测用临时库路径 + 假提交器）。
struct DataImportServiceOptions {
    std::function<std::string()> platform_db_path;  ///< `$DZTRADER_HOME/db/platform.db`
    std::function<std::string()> market_db_path;    ///< `$DZTRADER_HOME/db/market.db`
    std::filesystem::path configs_dir;              ///< 提供商配置文件所在目录
    /// `dzdp_gm` 可执行文件绝对路径（安装 / 构建树的 `dzdp_gm/` 子目录）。
    /// 提交前做一次存在性预检：不存在 → 502 `provider_spawn_failed`，**不**把失败藏的
    /// 202 + 异步 failed 里（契约 §2.12.2 的确定失败语义）。
    std::filesystem::path provider_executable;
    int store_busy_timeout_ms = 15000;  ///< 平台库写档（与 CLI 一致）
    /// 提交成功后的汇总通知（契约 §2.12.4「经既有通知通道推一条汇总通知（各计数 +
    /// 拒绝原因分类；不新增帧、不建新表）」）。生产注入 `NotifyDomainService`（现存
    /// `notify_ui` 通道 / 环形缓存，不是新帧也不是新表）；为空 = 不推送（只记审计日志）。
    /// 通知是 fire-and-forget：抛异常只记 WARN，不影响提交结论。
    std::function<void(const nlohmann::json&)> notifier;
};

/// 第三方导入的 REST 领域服务（契约 §2.12；无状态、线程/生命周期约定见文件头）。
class DataImportService {
public:
    /// 端点结果回调（在 IO 线程调用；`done` 至多一次）。
    using Done = std::function<void(ImportEndpointResult)>;

    /// @param options 装配参数
    /// @param submitter 命令提交器（生产 = `ProcessRunner`；单测 = 同步假实现）
    DataImportService(DataImportServiceOptions options, ImportCommandSubmitter submitter);

    /// `POST /api/data-import/batches`：校验 → 写批次头 → spawn 取数（不等待完成）。
    ///
    /// @param request_body 原始 JSON body
    /// @param operator_name 操作人（JWT advice 的 `user_id`；审计日志用，同时作为批次属主
    ///                      `created_by` 原样落库，#838）
    void create_batch(std::string request_body, std::string operator_name, Done done);

    /// `GET /api/data-import/batches?limit=N`：当前用户创建的最近批次（倒序）。
    ///
    /// @param limit 原始 query 值（空 = 默认 20；非数字 / 非正 → 400；>100 夹到 100）
    /// @param operator_name 当前用户（JWT 主体；列表只返回该用户创建的批次，#838）
    void list_batches(std::string limit, std::string operator_name, Done done);

    /// `GET /api/data-import/batches/{batch_id}`：批次详情（`ready` 附带重算的预览）。
    ///
    /// 对「结果未确认」的批次（`committing` + `failure.code=commit_unconfirmed`）先 spawn
    /// 一次 `dzdp_gm gc --committing-stale-seconds 0 --batch-id N` 核对结果（契约 §2.12.4：
    /// dzweb 在下一次读取详情时核对），再回读批次；核对失败不影响返回（仍是未确认）。
    /// @param operator_name 当前用户（非属主 → 403 `batch_not_owned`，判定先于预览 / 核对）
    void get_batch(std::string batch_id, std::string operator_name, Done done);

    /// `POST /api/data-import/batches/{batch_id}/commit`：属主判定 → 状态机 → 版本比对 → spawn。
    ///
    /// @param request_body 原始 JSON body（`{"market_version":"..."}`）
    /// @param operator_name 当前用户（非属主 → 403 `batch_not_owned`，判定先于状态机）
    void commit(std::string batch_id,
                std::string request_body,
                std::string operator_name,
                Done done);

    /// `POST /api/data-import/batches/{batch_id}/cancel`：属主判定 → 状态机 → spawn 取消。
    ///
    /// @param operator_name 当前用户（非属主 → 403 `batch_not_owned`，判定先于状态机）
    void cancel(std::string batch_id, std::string operator_name, Done done);

    /// `GET /api/data-import/providers`：提供商目录 + 逐条目的配置状态与脱敏投影（契约
    /// §2.12.1；仅 admin，权限由 controller 判）。配置文件缺失时由配置模块自愈生成默认值
    /// （AGENTS §一.6）。文件读 / 解析失败**不**回落默认值、也**不**让端点失败：每个条目
    /// `status=corrupt` + `config_error` 保留原因（配置模块保证消息只含路径 + 稳定原因码，
    /// 不含 token），整页仍可用于定位。`config` 只投影给 `config.provider` 与条目 `id`
    /// 相同的提供商（按提供商隔离）。
    void list_providers(Done done);

    /// `PUT /api/data-import/providers/{provider}`：body 字段级 merge + 基本校验 + 原子
    /// 落盘（契约 §2.12.1）。`token` 缺失 / 空串 / `"****"` = 保留旧值（与交易接口密码
    /// 占位符同口径）；`endpoint` 缺失 = 保留旧值。不做连通性探测——那要真连终端且消耗
    /// 配额，连通性错误在取数时暴露。配置在下一次取数（子进程启动）时生效，无需重启。
    /// 成功响应 `{"ok":true,"config":{…},"status":"configured"}`：保存校验保证 token 非空、
    /// endpoint 合法，`status` 是服务端回读事实（前端不得自行推导）。
    ///
    /// @param provider_id 路径里的提供商标识（不在目录 → 400 `invalid_provider`）
    /// @param request_body 原始 JSON body
    /// @param operator_name 操作人（审计日志用）
    void update_provider(std::string provider_id,
                         std::string request_body,
                         std::string operator_name,
                         Done done);

private:
    /// 提供商配置文件完整路径（`<configs_dir>/dzdp_gm.json`；路径规则由配置模块唯一给出）。
    [[nodiscard]] std::filesystem::path provider_config_path() const;
    /// 详情装配（状态机 + 预览 + 结果未确认核对）；`done` 至多一次。
    /// 属主判定先于核对与预览（非属主 403，不 spawn、不重算预览）。
    void respond_batch_detail(std::int64_t batch_id,
                              std::string operator_name,
                              Done done,
                              bool allow_reconcile);

    /// 由已读到的批次行装配 200 详情（源码：状态机 → 预览）。
    void respond_detail_row(const marketstore::ImportBatchRow& batch, Done done);

    /// 取数子进程结束后的收敛（失败分类落库；成功由 CLI 自己写 ready）。
    void on_fetch_finished(std::int64_t batch_id, const ImportCommandOutcome& outcome);

    /// 提交子进程结束后的响应映射（三种失败语义的唯一判定处）。
    void finish_commit(std::int64_t batch_id,
                       std::string provider,
                       std::string mode,
                       const std::string& operator_name,
                       const ImportCommandOutcome& outcome,
                       Done done);

    /// 取消失败 / 成功后的响应映射。
    void finish_cancel(std::int64_t batch_id,
                       std::string provider,
                       std::string mode,
                       const std::string& operator_name,
                       const ImportCommandOutcome& outcome,
                       Done done);

    DataImportServiceOptions options_;
    ImportCommandSubmitter submitter_;
    std::shared_ptr<DataImportStore> store_;
};

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_DATA_IMPORT_SERVICE_H_
