#ifndef DZTRADER_WEBUI_CONFIG_H_
#define DZTRADER_WEBUI_CONFIG_H_

#include <filesystem>
#include <string>
#include <cstddef>
#include <cstdint>

namespace dztrader::webui {

/// 默认 admin 密码（配置文件未显式指定时使用）。
/// 弱密码，部署后应立即修改；`must_change_password` 不在此路径置位（系统默认口令
/// 走「默认密码告警 + 首次登录提示」，管理员重置才强制改密，见 #202 决策）。
constexpr const char* kDefaultAdminPassword = "88888888";

/// 默认口令告警文案的**唯一真相源**（契约 rest §2.1 / webui-ws §2.3）。
///
/// 同时用于 REST 登录响应 `default_password_warning.message` 与 WS
/// `default_password_warning` 推送 payload；前端只展示后端下发的这条文案，
/// 不得自行拼接或硬编码（#202：改一端必漂移）。
/// 文案只说「默认密码」这一事实，**不回显具体口令值**。
constexpr const char* kDefaultPasswordWarningMessage =
    "系统正在使用默认管理员密码，存在安全风险，请尽快修改密码";

/// 策略文件工作区 / 传输配置（契约 rest §2.14 / ADR 0099，issue #1315 / #1316）。
/// `max_concurrent_transfers`：1..64（默认 2）；`transfer_timeout_sec`：1..3600（默认 120）；
/// `max_versions_per_file`：0..100（默认 5，0 = 不留版本）；`version_retention_days`：1..3650
/// （默认 30）；`audit_retention_days`：1..3650（默认 90）；
/// 仅配置文件可改，不暴露到 `/api/settings/webui` 写入面（进程启动读取）。
struct StrategyFilesConfig {
    std::size_t max_concurrent_transfers = 2;
    int transfer_timeout_sec = 120;
    /// 每个文件保留的活跃版本快照上限（0 = 不留版本）；超量时最旧版本被清理。
    int max_versions_per_file = 5;
    /// 版本快照 / 回收站备份的保留天数（1..3650）。
    int version_retention_days = 30;
    /// 策略文件审计行保留天数（1..3650）。
    int audit_retention_days = 90;
};

struct WebuiConfig {
    /// 监听地址。默认 "0.0.0.0"（全部网卡，局域网使用），main.cpp 对非回环地址
    /// 打启动 WARN；仅配置文件可改，运行期不可热改。
    std::string server_listen = "0.0.0.0";
    uint16_t server_port = 8080;
    std::string log_level = "info";
    std::string jwt_secret;
    uint32_t token_ttl_sec = 3600;
    /// 刷新令牌有效期（秒，契约 rest §2.7）：默认 604800（7 天），范围 3600–2592000
    /// 由 `PUT /api/settings/webui` 校验；运行期经共享持有者热生效。
    uint32_t refresh_ttl_sec = 604800;
    std::string admin_username = "admin";
    std::string admin_password = kDefaultAdminPassword;
    /// 是否使用了默认密码（配置文件未指定时为 true）
    bool admin_password_is_default = false;
    /// NOTIFY_UI 缓存条数，0 = 不缓存
    size_t notify_cache_size = 100;
    /// NOTIFY_UI 去重冷却（秒）：同一指纹经该时长后才允许作为新条目重新出现（ADR 0060）。
    /// 默认必须**大于**进程侧持续故障通知间隔（td 持久化 5 分钟，契约 td-data-sync §4），
    /// 否则持续故障每次通知都跨冷却成为新条目、`count` 无法折叠（ADR 0061 / #530 M1）。
    /// **去重只有一个可配时间参数**：历史实现另有一个「窗口」参数，但它从未参与判定
    /// （#539 M1 / ADR 0064），已删除。
    int notify_dedup_cooldown_sec = 600;
    /// 策略文件工作区 / 传输配置（#1315；仅配置文件可改，不经 `/api/settings/webui`）。
    StrategyFilesConfig strategy_files;
};

/// 判断监听地址是否只对回环可达（#201：管理面无 TLS，非回环即在网络上明文可达）。
///
/// 判定对象是**语义上是否仅本机可达**（不是「drogon 是否接受该写法」）：IPv4 回环段
/// `127.0.0.0/8` 字面量、IPv6 `::1`（含 `0:0:0:0:0:0:0:1`，允许 `[...]` 形式），
/// 外加 `localhost` 主机名特例（大小写/首尾空白不敏感）。
/// 其余一律返回 false——通配地址（`0.0.0.0` / `::`）、本机其他网卡地址、其他主机名、
/// 空串，以及任何无法解析为上述形态的字符串（含带端口的写法）。
/// 方向刻意保守：误判为「暴露」只多一条启动告警，误判为「回环」会漏报管理面暴露。
///
/// 注意：drogon 的 `addListener` 只接受裸 IP 字面量，主机名与 `[...]` 写法会在启动期
/// FATAL 退出；本函数不做「该值能否启动」的保证（那是配置校验的事，不在本票范围）。
bool is_loopback_listen(const std::string& listen);

/// 加载 webui.json 配置。文件不存在或解析失败抛 std::runtime_error。
WebuiConfig load_webui_config(const std::filesystem::path& json_path);

/// 生成默认 webui.json 配置文件(jwt_secret 随机生成)。
/// 文件已存在时不覆盖。失败抛 std::runtime_error。
/// server 段带 `_comment` 键说明暴露面（JSON 无注释语法；加载器忽略未知键）。
void generate_default_config(const std::filesystem::path& json_path);

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_CONFIG_H_
