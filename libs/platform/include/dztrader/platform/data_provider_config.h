/**
 * @file data_provider_config.h
 * @brief 数据提供商凭据配置：唯一读写实现（#819 `dzdp_gm` 与 #822 WebUI 共用）
 *
 * 归属与分工：本模块是「数据提供商凭据」的唯一解析 / 落盘 / 校验 / 脱敏实现。
 * #819 的 `dzdp_gm` 取数进程读它拿提供商标识、终端地址与访问令牌；#822 的 WebUI 配置页
 * （REST 投影 + 保存）复用同一份，不另写解析——两个进程对同一个文件只允许有一套
 * 「默认值 / 字段回落 / 校验 / 脱敏」口径，各写一套必然漂移。
 *
 * 物理文件：`<configs_dir>/dzdp_gm.json`（见 {@link kDataProviderConfigFileName}）。
 * `configs_dir` 由调用方传入（通常是 `DZTRADER_HOME` 下的 `configs/`，由 paths:: 解析），
 * 本模块刻意不依赖 paths::——单测因此可以在任意临时目录里跑，不碰真实 home。
 * 文件缺失时由 {@link load_or_create_data_provider_config} 自动生成默认值，仓库不保留
 * 模板文件（AGENTS §一.6）。
 *
 * 字段固定（provider / enabled / endpoint / token）：缺失字段回落默认值，不认识的字段
 * 忽略。v1 只有掘金量化（{@link kDataProviderIdGm}），provider 目录与 `dzdp_<id>`
 * 可执行目标同源。
 *
 * **明文存 token 的理由**：系统必须拿这个 token 去连提供商终端，不存在可逆加密的干净
 * 解法——密钥无论放哪都只是把明文换个位置，而复杂化只会让运维多一处会配错的东西。
 * 安全边界由文件权限 + 仅 admin 可读写承担，与既有交易接口凭据配置同构
 * （契约 td-config「明文存储 / 上报脱敏」，契约 rest §2.12.1 同口径）。
 *
 * **脱敏纪律**：token 只允许存在于配置文件与内存结构体，日志 / 异常消息 / REST 投影 /
 * 帧 payload 一律不得含明文：
 *   - 本模块**不打印任何日志**（无 spdlog 依赖），异常消息只带路径与原因；
 *   - 对外投影一律走 {@link data_provider_config_safe_json}（token 恒为 `"****"`）；
 *   - 调用方自己拼的自由文本（上游错误消息等）可能夹带 token，用
 *     {@link redact_data_provider_token} 兜一道。
 *
 * **为什么非法即失败**：文件存在但 JSON 解析失败 / 字段类型非法时抛
 * `std::runtime_error`，**不**静默回落默认值。凭据是运维资产：静默回落 = 把 token
 * 清空后继续运行，故障在下游表现为「未配置」，真正原因（文件被写坏）被掩盖；明确失败
 * 才能让调用方给出可操作提示（去配置文件或 WebUI 修正）。缺失字段仍回落默认值——那是
 * 正常的向前兼容形态，与「非法」不是一回事。
 */
#ifndef DZTRADER_PLATFORM_DATA_PROVIDER_CONFIG_H_
#define DZTRADER_PLATFORM_DATA_PROVIDER_CONFIG_H_

#include <filesystem>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace dztrader::platform {

/// 数据提供商配置文件文件名：`<configs_dir>/dzdp_gm.json`（仓库不保留模板文件）
inline constexpr std::string_view kDataProviderConfigFileName = "dzdp_gm.json";

/// 唯一支持的提供商标识（v1 只有掘金量化；与 `dzdp_<id>` 可执行目标后缀同源）
inline constexpr std::string_view kDataProviderIdGm = "gm";

/// REST 的令牌脱敏占位符（契约 rest §2.12.1）：`GET /api/data-import/providers` 的
/// `config.token` 恒为它；`PUT` 收到它（或空串 / 缺失）表示「保留旧值」——与契约
/// td-config 的密码占位符同口径。
///
/// 本常量是**唯一真相源**：WebUI 的读写端点不得另写 `"****"` 字面量。
inline constexpr std::string_view kDataProviderTokenMask = "****";

/// 数据提供商凭据配置，与配置文件字段一一对应（字段固定，未知字段忽略）。
///
/// 注意：本结构体**没有**公开的 JSON 序列化——模块外只能通过
/// {@link data_provider_config_safe_json} 取脱敏投影，防止有人顺手 `json(cfg)` 把明文
/// token 带进日志或 REST 响应。读写由本模块的自由函数负责。
struct DataProviderConfig {
    /// 提供商标识（v1 仅 {@link kDataProviderIdGm}；其他值由校验拒绝）
    std::string provider = "gm";
    /// 是否启用（false 时取数直接拒绝，不尝试连接提供商）
    bool enabled = true;
    /// 终端地址 `host:port`（如 `192.168.0.20:7001`），形态规则见
    /// {@link data_provider_config_problem}
    std::string endpoint;
    /// 明文访问令牌；**绝不写日志 / 异常 / 序列化投影**
    std::string token;
};

/// 默认配置：provider=gm / enabled=true / endpoint 与 token 为空串。
///
/// 与 {@link DataProviderConfig} 的成员默认值同一口径；文件缺失时落盘的就是它。
DataProviderConfig default_data_provider_config();

/// `<configs_dir>/`{@link kDataProviderConfigFileName}（只拼路径，不创建目录）。
std::filesystem::path data_provider_config_path(const std::filesystem::path& configs_dir);

/// 读取配置。
///
/// - 文件不存在：先把默认值原子落盘（自动创建父目录），再返回默认值——调用方永远拿到
///   一份可用的配置，且运维 / WebUI 之后有文件可改。
/// - 文件存在：解析 + 解码。缺失字段回落默认值，不认识的字段忽略；返回前**不**重写文件。
/// - **非法即失败**：JSON 解析失败 / 根不是 object / 字段类型非法 → 抛
///   `std::runtime_error`（不静默回落默认值，见文件头「为什么非法即失败」）。异常消息
///   只含文件路径与原因，不含文件内容（防 token 片段被调用方记进日志）。
///
/// @param path 配置文件完整路径（通常由 {@link data_provider_config_path} 拼出）
/// @throw std::runtime_error 文件存在但不可读 / JSON 非法 / 字段类型非法，或缺失时落盘失败
DataProviderConfig load_or_create_data_provider_config(const std::filesystem::path& path);

/// 原子写入配置（`io::save_json_atomic`：同目录 tmp → rename，旧文件不会半截）。
///
/// 父目录不存在时创建。写失败抛 `std::runtime_error`（消息含路径，不含 token）。
/// **不校验**配置内容——可用性校验是 {@link data_provider_config_problem} 的职责，
/// 调用方（如 #822 保存端点）先校验再落盘。
///
/// @param path   配置文件完整路径
/// @param config 要写入的配置（token 以明文写入文件，这是本模块的设计）
/// @throw std::runtime_error 目录创建 / 打开 / 写入 / close / rename 失败
void save_data_provider_config(const std::filesystem::path& path, const DataProviderConfig& config);

/// 可用性校验（取数前调用）。
///
/// @return `nullptr` = 可用；否则为静态短码，按下面顺序**短路**判定：
///   - `"provider_unknown"`：provider 不是 {@link kDataProviderIdGm}
///   - `"provider_disabled"`：enabled == false
///   - `"token_empty"`：token 为空
///   - `"endpoint_invalid"`：endpoint 形态非法
///
/// endpoint 规则：恰好一个 ':'，host 段非空且不含空白，port 段为 1–65535 的十进制数
/// （`192.168.0.20:7001` 合法；`host:0` / `host:65536` / `localhost` / `a:b:c` 非法）。
/// 不做连通性探测——那需要真连终端且消耗提供商配额，连通性错误在真正取数时暴露。
const char* data_provider_config_problem(const DataProviderConfig& config) noexcept;

/// 保存校验（写端点用）：提供商标识 / 令牌 / 终端地址的基本校验，**不判 enabled**。
///
/// 停用是合法配置（`enabled=false` 由取数端拒绝，不是「写不进去的脏数据」），因此保存
/// 校验与 {@link data_provider_config_problem} 的「取数可用性」口径必须分开：两者共用
/// 同一份字段校验实现，取数校验在共用实现之前先判 provider（顺序同下）与 `enabled`，
/// 保存校验只走共用实现。
///
/// @return `nullptr` = 字段合法；否则为静态短码，按下面顺序**短路**判定：
///   - `"provider_unknown"`：provider 不是 {@link kDataProviderIdGm}
///   - `"token_empty"`：token 为空
///   - `"endpoint_invalid"`：endpoint 形态非法（规则同 {@link data_provider_config_problem}）
const char* data_provider_config_save_problem(const DataProviderConfig& config) noexcept;

/// REST 脱敏投影（契约 rest §2.12.1 的 `providers[].config` / PUT 回读）：
/// `{"token":"****","endpoint":"…"}`。
///
/// 只投影契约列出的两个字段：`provider` 是响应外层数组元素的键、`enabled` 不在 REST
/// 投影内（它只存在于配置文件，取数端据此拒绝）。token 恒为
/// {@link kDataProviderTokenMask}，任何响应路径都不得出现明文。
nlohmann::json data_provider_config_safe_json(const DataProviderConfig& config);

/// 把 `text` 中出现的明文 token 子串全部替换为 `"<TOKEN>"`。
///
/// 给调用方兜底：上游错误消息 / SDK 返回文本可能夹带 token（如鉴权失败的 URL 或请求
/// 回显），写日志或回给前端前先过这一道。token 为空时原样返回（空串会把全文替换掉）。
std::string redact_data_provider_token(std::string_view text, const DataProviderConfig& config);

}  // namespace dztrader::platform

#endif  // DZTRADER_PLATFORM_DATA_PROVIDER_CONFIG_H_
