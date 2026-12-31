#ifndef DZTRADER_WEBUI_NOTIFY_CACHE_H_
#define DZTRADER_WEBUI_NOTIFY_CACHE_H_

#include <deque>
#include <optional>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>

namespace dztrader::webui {

/// 最近 NOTIFY_UI 消息的环形缓存 + 去重折叠（契约 notify-ui，ADR 0060 决策 4）。
/// max_size from WebuiConfig, 0 = disabled (add is no-op)。
///
/// 去重语义（唯一漏斗在 dzweb）：
/// - 指纹 = `source + "\x1f" + level + "\x1f" + account_id + "\x1f" + 归一化文本`；
///   `account_id` 是 payload 的可选字段（契约 notify-ui / ADR 0080 决策 7）：缺失或空串
///   落成空段，与加入该维度前的两两比较结果完全一致（缓存纯内存、不持久化，兼容成立）。
///   必须有这一维：归一化会把文本里的数字抹成 `#`，`账户 960390088 登录成功` 与
///   `账户 960390116 登录成功` 否则会落成同一指纹、在冷却内被折叠成一条（张冠李戴）。
/// - 归一化文本 = 把连续数字、`HH:MM:SS` 类时间串、价格类小数替换为占位符，
///   使「同一事件、不同订单号/时间戳」落成同一指纹；
/// - 同指纹在该指纹**最后一次出现**之后 `cooldown` 秒内**合并为一条**：`count++`、
///   就地更新 `timestamp`（最后发生时间）、把本次 `{timestamp, message}` 追加进 `recent`
///   （首次折叠以折叠前条目作为首项；按发生时间稳定升序、只保留最近 `kRecentMax` 条，
///   丢弃最旧；顶层 `message` 始终保持首条事件正文），返回该条目供调用方广播；
///   **不新增条目**；`count > 1` 时必有 `recent`（ADR 0098 决策 6）；
/// - 超过 `cooldown`：视为新事件，新增条目并重置计数。冷却判定依据是**该指纹最后一次
///   出现的时间**（不是条目的创建时间），符合「持续故障」与「已恢复后再次发生」两种情况。
///
/// **只有一个时间参数**（#539 M1 / ADR 0064）：历史实现另有一个 `dedup_window_sec`，
/// 但它只参与 `<=0` 的开关判定、从未参与 `age` 比较——填 60 还是 600 行为完全相同，
/// 实际折叠只由冷却约束。该参数与 `set_dedup()` 已删除，契约同步改为「仅冷却可配」。
///
/// 线程安全: 依赖 dzweb 固定单线程事件循环(thread_num=1), 所有访问均发生在主循环串行执行,
/// 故不加锁。若未来引入多线程必须重新评估加锁。
class NotifyCache {
public:
    /// 折叠明细 `recent` 的上限（契约 notify-ui / ADR 0098 决策 6）。
    static constexpr size_t kRecentMax = 20;

    /// @param max_size 环形缓存上限，0 = 禁用写入
    /// @param dedup_cooldown_sec 去重冷却（秒），<=0 表示**关闭去重**（不折叠，每条都作为新条目）。
    ///        默认 600（ADR 0061）：必须大于产生侧持续故障通知间隔（td 持久化 5 分钟），
    ///        否则持续故障每条通知都跨冷却成为新条目、`count` 无法累加。
    explicit NotifyCache(size_t max_size, int dedup_cooldown_sec = 600)
        : max_size_(max_size),
          dedup_cooldown_sec_(dedup_cooldown_sec) {}

    /// 运行时调整缓存上限。设为 0 表示禁用写入(不清空已有缓存)；
    /// 缩小到小于当前条数时,由后续 add() 逐条 pop_front 自然收敛。
    /// 依赖 dzweb 单线程事件循环串行执行,不加锁。
    void set_max_size(size_t max_size) { max_size_ = max_size; }

    /// 判断是否需要把一条 payload 折叠到已有条目上。
    ///
    /// @param payload 待处理的 NOTIFY_UI payload
    /// @param now_sec 当前 Unix 秒（调用方注入，便于测试）
    /// @return 命中已有条目时返回其**折叠后的 payload**（已更新 `count`、`timestamp` 与
    ///         `recent` 折叠明细）；未命中返回 nullopt 表示这应作为新条目。
    ///
    /// 命中时调用方**不得**再调 add()：缓存条目已就地更新，只需广播返回值即可。
    /// 未命中时调用方应调 add()（它会补 `count=1` 并遵守 max_size）。
    [[nodiscard]] std::optional<nlohmann::json> try_fold(const nlohmann::json& payload,
                                                         int64_t now_sec) {
        if (max_size_ == 0 || dedup_cooldown_sec_ <= 0) {
            return std::nullopt;
        }
        const std::string fp = fingerprint(payload);
        if (fp.empty()) {
            return std::nullopt;
        }
        // 从新到旧扫描：同一指纹的最近一条优先（环形缓存有上限，旧条目可能已被挤出）。
        for (auto it = messages_.rbegin(); it != messages_.rend(); ++it) {
            auto& entry = *it;
            if (fingerprint(entry) != fp) {
                continue;
            }
            const int64_t last_seen = entry.value("timestamp", static_cast<int64_t>(0));
            const int64_t age = now_sec - last_seen;
            // 冷却已过：视为新事件，交给调用方 add()（不在这里返回命中）。
            if (age >= dedup_cooldown_sec_) {
                return std::nullopt;
            }
            // 冷却内一律合并计数：是同一事件，或同一故障的延续。
            const int prev_count = entry.value("count", 1);
            // 折叠前时间戳（首条事件时间）：缺失时回退 now_sec。
            const int64_t prev_ts =
                entry.contains("timestamp") && entry["timestamp"].is_number_integer()
                    ? entry["timestamp"].get<int64_t>()
                    : now_sec;
            // 折叠明细：已有则沿用（防御损坏值按首次折叠重建），首次折叠以折叠前条目
            // 作为首项；随后把本次事件插入到稳定升序位置（同秒旧在前、新在末）。
            nlohmann::json existing = nlohmann::json::array();
            if (entry.contains("recent") && entry["recent"].is_array()) {
                existing = entry["recent"];
            } else {
                existing.push_back(nlohmann::json{{"timestamp", prev_ts},
                                                  {"message", entry.value("message", "")}});
            }
            const nlohmann::json current =
                nlohmann::json{{"timestamp", now_sec}, {"message", payload.value("message", "")}};
            nlohmann::json recent = nlohmann::json::array();
            bool placed = false;
            for (const auto& item : existing) {
                const int64_t item_ts =
                    item.contains("timestamp") && item["timestamp"].is_number_integer()
                        ? item["timestamp"].get<int64_t>()
                        : int64_t{0};
                if (!placed && now_sec < item_ts) {
                    recent.push_back(current);
                    placed = true;
                }
                recent.push_back(item);
            }
            if (!placed) {
                recent.push_back(current);
            }
            // 只保留最近 kRecentMax 条，从最旧端丢弃。
            if (recent.size() > kRecentMax) {
                nlohmann::json trimmed = nlohmann::json::array();
                const size_t drop = recent.size() - kRecentMax;
                for (size_t i = drop; i < recent.size(); ++i) {
                    trimmed.push_back(recent.at(i));
                }
                recent = std::move(trimmed);
            }
            entry["recent"] = std::move(recent);
            entry["count"] = prev_count + 1;
            // 顶层 timestamp = 最近一次事件时间（乱序到达时取两者较新值，回退不倒退）。
            entry["timestamp"] = now_sec > prev_ts ? now_sec : prev_ts;
            return entry;
        }
        return std::nullopt;
    }

    /// 新增一条通知。调用方已通过 try_fold 确认未命中。
    /// 未折叠条目 `count` 恒为 1（`count` / `recent` 均由 dzweb 折叠漏斗写入，发送侧不填）、
    /// 剥掉 `recent`；超上限时 pop_front。
    /// @return 实际写入缓存的条目（含补齐的 `count`，不含 `recent`）——调用方应广播**这个**值，
    ///         而不是原始 payload，否则 WS 增量缺 `count` 字段（与 REST 基线不同形）。
    nlohmann::json add(const nlohmann::json& payload) {
        nlohmann::json entry = payload;
        // 未折叠条目不带折叠明细：发送侧不填，payload 自带的一律剥掉（ADR 0098 决策 6）。
        if (entry.contains("recent")) {
            entry.erase("recent");
        }
        // 未折叠条目计数恒为 1：发送侧不填 count，若 payload 自带（含 >1 且无 recent 的违约形态）
        // 一律归一化，保证「count > 1 必有 recent」不变量。
        entry["count"] = 1;
        if (max_size_ == 0) {
            return entry;  // 缓存禁用：仍返回补齐后的条目供广播
        }
        if (messages_.size() >= max_size_) {
            messages_.pop_front();
        }
        messages_.push_back(entry);  // 拷一份进缓存，返回的 entry 独立
        return entry;
    }

    std::vector<nlohmann::json> get_all() const { return {messages_.begin(), messages_.end()}; }

    /// 指纹归一化（公开供测试）：`source\x1flevel\x1faccount_id\x1f归一化文本`。
    /// 归一化把连续数字 / 时间串 / 小数替换为 `#`，使订单号、时间戳、价格不影响指纹。
    /// `account_id`（可选字段，ADR 0080 决策 7）参与指纹：不同账户的同类消息不得折叠成
    /// 一条；字段缺失 / 非字符串 / 空串时该段为空，指纹与加入该维度前一致。
    [[nodiscard]] static std::string fingerprint(const nlohmann::json& payload) {
        const std::string source = payload.value("source", "");
        const std::string level = payload.value("level", "");
        const std::string message = payload.value("message", "");
        if (source.empty() && level.empty() && message.empty()) {
            return {};
        }
        const std::string account_id =
            payload.contains("account_id") && payload["account_id"].is_string()
                ? payload["account_id"].get<std::string>()
                : std::string{};
        return source + '\x1f' + level + '\x1f' + account_id + '\x1f' + normalize(message);
    }

    /// 文本归一化：连续数字（含小数、带千分位逗号、时间串）统一替换为单个 `#`。
    /// 只替换数字，保留 ASCII 标点与中文，避免归一化过度把不同事件合并。
    [[nodiscard]] static std::string normalize(const std::string& text) {
        std::string out;
        out.reserve(text.size());
        bool in_number = false;
        for (const char c : text) {
            const bool is_digit = c >= '0' && c <= '9';
            // 数字内部的 `.` `,` `:` `-` 视为同一数字的一部分（覆盖 1,234.56 / 14:05:23 /
            // 2026-11-27）。
            const bool is_number_sep = in_number && (c == '.' || c == ',' || c == ':' || c == '-');
            if (is_digit || is_number_sep) {
                if (!in_number) {
                    out.push_back('#');
                }
                in_number = true;
                continue;
            }
            in_number = false;
            out.push_back(c);
        }
        return out;
    }

private:
    size_t max_size_;
    int dedup_cooldown_sec_;
    std::deque<nlohmann::json> messages_;
};

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_NOTIFY_CACHE_H_
