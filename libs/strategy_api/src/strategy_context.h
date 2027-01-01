/**
 * @file strategy_context.h
 * @brief 策略运行时上下文（dztrader::Context 内部实现，不暴露给 C API 头文件）
 */
#ifndef DZTRADER_STRATEGY_API_STRATEGY_CONTEXT_H_
#define DZTRADER_STRATEGY_API_STRATEGY_CONTEXT_H_

#include <dztrader/shm/channel_meta.h>
#include <dztrader/shm/writer.h>
#include <dztrader/shm/reader.h>
#include <dztrader/shm/named_semaphore.h>
#include <dztrader/shm/order_id_meta.h>
#include <dztrader/core/env.h>
#include <dztrader/core/exception.h>
#include <dztrader/core/string_util.h>
#include <dztrader/core/this_process.h>
#include <dztrader/core/core_struct.h>
#include <dztrader/core/path.h>
#include <dztrader/core/core_data_type.h>
#include <dztrader/api.h>
#include <dztrader/types.h>
#include <dztrader/date_time/date_time.h>
#include <dztrader/error_code.h>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <iostream>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "timer_heap.h"
#include <dztrader/trading/td_ingest.h>

namespace dztrader {

/// 策略进程统一身份名: stg.<strategy_id>（无 pid 后缀, 重启复用同名, 身份稳定）。
/// 与 master make_subscriber_name (process_supervisor.cpp) 的 Strategy 分支一致,
/// 是事件通道 reader/writer/信号量名与行情订阅 instance_id 的唯一构造点。
inline std::string strategy_identity(const std::string& strategy_id) {
    return std::format("{}.{}", STRATEGY_PREFIX, strategy_id);
}

/// wall clock: 到下一个本地时间点(距午夜毫秒)的延迟; 已过/恰好相等 -> 次日
inline std::chrono::milliseconds next_time_of_day_delay(int32_t time_of_day_ms) {
    const int32_t now_tod = DateTime::local_now().millisecs_since_midnight();
    int64_t delta = static_cast<int64_t>(time_of_day_ms) - now_tod;
    if (delta <= 0) {
        delta += 86'400'000;
    }
    return std::chrono::milliseconds{delta};
}

/// 策略运行环境（api.h 不透明句柄 dztrader::Context 的实现体）。
struct Context {
    Context(const std::string& strategy_id,
            const std::string& md_source_name,
            const std::string& chn_event_name,
            const std::filesystem::path& chn_event_dir,
            const std::string& chn_order_id_name,
            const std::filesystem::path& chn_order_id_dir,
            const std::filesystem::path& chn_md_dir,
            const std::optional<std::string>& home_override = std::nullopt)
        : sem{dztrader::strategy_identity(strategy_id)},
          md_reader{dztrader::shm::Reader::create(checked_md_source_name(md_source_name),
                                                  chn_md_dir,
                                                  dztrader::strategy_identity(strategy_id))},
          event_reader{dztrader::shm::Reader::create(
              chn_event_name, chn_event_dir, dztrader::strategy_identity(strategy_id))},
          event_writer{dztrader::shm::MultiWriter::create(
              chn_event_name, chn_event_dir, dztrader::strategy_identity(strategy_id))},
          order_id{
              dztrader::shm::OrderIdMeta::open_or_create(chn_order_id_name, chn_order_id_dir)} {
        dztrader::copy_string(this->md_source_name, checked_md_source_name(md_source_name).c_str(),
                              true);
        dztrader::copy_string(this->strategy_id, strategy_id.c_str(), true);
        strategy_home = home_override ? *home_override : dztrader::this_process::exe_dir().string();
        // api.h 契约: 策略目录以分隔符结尾, 便于调用方直接拼接文件名。
        // path::preferred_separator 在 Windows 是 wchar_t; 显式收窄为 char 表达意图,
        // 不依赖编译器对常量折叠的告警抑制 (GCC 侧本就是 char)。
        constexpr char kPreferredSeparator =
            static_cast<char>(std::filesystem::path::preferred_separator);
        if (!strategy_home.empty() && strategy_home.back() != kPreferredSeparator) {
            strategy_home.push_back(kPreferredSeparator);
        }
    }

    Context()
        : Context(default_strategy_id(),
                  default_md_source(),
                  dztrader::CHANNEL_NAME_EVENT,
                  dztrader::paths::shm(),
                  dztrader::CHANNEL_NAME_ORDER_ID,
                  dztrader::paths::shm(),
                  dztrader::paths::shm(),
                  default_strategy_home()) {}

    // ── 第一热区：等待 + 行情 ────────────────────────────────
    dztrader::shm::NamedSemaphore sem;
    dztrader::shm::Reader md_reader;
    dztrader::InstanceId md_source_name{};

    // ── 第二热区：事件读取 ──────────────────────────────────
    dztrader::shm::Reader event_reader;

    // ── 第三热区：事件写入 / 交易 ────────────────────────────
    dztrader::shm::MultiWriter event_writer;
    dztrader::shm::OrderIdMeta order_id;
    dztrader::StrategyId strategy_id{};

    // ── 冷区 ────────────────────────────────────────────────
    std::string strategy_home;
    std::set<std::string> md_desired_instruments;

    // ── TD ingest 区 (账户级 seq 水位, 契约 strategy "SDK ingest 过滤职责") ──
    /// 纯逻辑 gate: W 过滤 / 断档 / 倒退重置 / 成交去重 (无 shm/db 依赖)。
    /// 线程契约: 仅 dz_next_event 派发路径 (单线程) 使用。
    dztrader::TdIngestGate ingest_gate;

    /// 本地回补帧环形缓冲: 模拟 shm 帧布局 (dztrader::FrameHeader + OrderReport/TradeReport 等
    /// 回报 payload), 不写真实共享内存。
    /// 断档回补查询结果按 seq 序归并后入此缓冲, dz_next_event 前置 FIFO 派发。
    /// 槽数评估 (评审发现 3 Fix): 四表最坏回补 4×(to-from+1) 帧, gap 区间内每表至多一行/seq;
    /// 512 槽容纳 gap 宽 ~128 seq 的四表满帧 (dztrader::OrderReport 约 200B, 512 槽 <100KB,
    /// dztrader::Context 冷区堆分配可承受)。溢出不再静默丢帧: 记 ERROR 且拦截触发帧,
    /// 宁缺勿乱 (见 enqueue_replay_frame 注释)。
    /// 注意: 槽须容纳最大 payload dztrader::OrderReport (含 seq, 远大于 16B) —
    /// 勿抄 TimerFrameSlot 的 static_assert(sizeof==16), 用联合容纳四帧 payload。
    static constexpr uint32_t REPLAY_FRAME_SLOTS = 512;
    struct alignas(8) ReplayFrameSlot {
        dztrader::FrameHeader header;
        union {
            dztrader::OrderReport order;
            dztrader::TradeReport trade;
            dztrader::PositionInfo position;
            dztrader::TradingAccount account;
        } payload;
    };
    /// 槽 payload 容量 (联合最大成员) — enqueue_replay_frame 上界钳制用。
    static constexpr uint32_t REPLAY_FRAME_MAX_PAYLOAD = sizeof(ReplayFrameSlot::payload);
    std::array<ReplayFrameSlot, REPLAY_FRAME_SLOTS> replay_frames{};
    uint32_t replay_frame_head = 0;   ///< 下一个可写槽位
    uint32_t replay_frame_count = 0;  ///< 待领取帧数

    /// 回补帧先行时暂存的触发帧 (完整帧副本): 回补 replay 清空前不返回,
    /// 保证交付序 = 回补行 → 触发帧 → 暂存帧 (契约 td-data-sync §回补交付序)。
    /// has_deferred_user_frame=false 时内容无效; 下一轮 defer 前不会被改写。
    std::vector<std::byte> deferred_user_frame;
    bool has_deferred_user_frame = false;

    /// 入回补帧缓冲 (FIFO)。
    /// 缓冲满 (仅 gap 区间过宽时发生): 记 ERROR 并返回 false, 调用方 (handle_gap)
    /// 拦截触发帧 (保证帧不丢、触发帧也不放行, 宁缺勿乱)。返回 true = 已入缓冲。
    /// 终检发现 C【Important】: 触发帧/后续帧暂存路径按 frame_size 全量拷贝, 帧头
    /// 损坏/版本错配 (payload_size 超槽) 时 memcpy 越界写坏相邻槽 — 加上界钳制,
    /// 超槽 (槽容量 = 联合最大 payload) 记 ERROR 并返回 false (宁缺勿乱)。
    bool enqueue_replay_frame(dztrader::FrameType type,
                              const void* payload,
                              uint32_t payload_size) {
        if (replay_frame_count >= REPLAY_FRAME_SLOTS) {
            std::cerr << "replay frame buffer overflow, backfill truncated" << '\n';
            return false;
        }
        if (payload_size > REPLAY_FRAME_MAX_PAYLOAD) {
            std::cerr << "replay frame payload too large, frame dropped" << '\n';
            return false;
        }
        auto& slot = replay_frames[replay_frame_head];
        slot.header.frame_size = sizeof(dztrader::FrameHeader) + payload_size;
        slot.header.frame_type = type;
        std::memcpy(&slot.payload, payload, payload_size);
        replay_frame_head = (replay_frame_head + 1) % REPLAY_FRAME_SLOTS;
        ++replay_frame_count;
        return true;
    }
    /// 取下一帧回补帧 (缓冲空返回 nullptr)
    [[nodiscard]] const void* pop_replay_frame() {
        if (replay_frame_count == 0) {
            return nullptr;
        }
        const uint32_t idx =
            (replay_frame_head + REPLAY_FRAME_SLOTS - replay_frame_count) % REPLAY_FRAME_SLOTS;
        --replay_frame_count;
        return &replay_frames[idx];
    }

    /// 断档回补重试状态 (契约 td-data-sync §5 "耗尽放行"): 首次回补查得行数
    /// 不足以覆盖 gap 区间 (触发帧到达 ≠ persist 已提交的在途窗口) 时, 保留
    /// gap 待重试并拦截触发帧 (宁缺勿乱); 每次dz_next_event 调用重试一次
    /// (无 sleep, 调用间隔即天然"短重试"间隔), 覆盖后补发触发帧 + 回补帧
    /// (经 replay 缓冲), 重试耗尽 (kGapRetryMax, api.cpp 定义) 放行触发帧 + ERROR。
    /// 终检发现 B【Critical】: 重试期间到达的后续帧 (seq > 触发帧) 不得直接放行
    /// (会插到触发帧/回补帧之前, 同键时旧状态覆盖新状态且无再修复) — 统一暂存,
    /// 覆盖成功后按 seq 序 (回补行 → 触发帧 → 暂存帧) 经 replay 缓冲统一派发。
    struct GapRetryState {
        /// 暂存的后续帧 (重试期间拦截, 覆盖/耗尽时按序补发)。
        /// 上限对齐 replay 缓冲容量 (512), 超出丢弃 + ERROR (宁缺勿乱)。
        struct StagedFrame {
            dztrader::FrameType type{};
            std::vector<std::byte> payload;
        };
        static constexpr size_t kMaxStaged = 512;

        bool active = false;
        std::string account_id;
        uint64_t from = 0;                       ///< gap 起点 (含)
        uint64_t to = 0;                         ///< gap 终点 (含)
        uint32_t attempts = 0;                   ///< 已尝试次数 (首次计入)
        dztrader::FrameType trigger_type{};      ///< 被拦截触发帧的类型
        std::vector<std::byte> trigger_payload;  ///< 被拦截触发帧 payload 副本 (补发用)
        std::vector<StagedFrame> staged_frames;  ///< 重试期间拦截的后续帧 (FIFO, seq 序)

        void begin(const std::string& acct,
                   uint64_t f,
                   uint64_t t,
                   dztrader::FrameType type,
                   const std::byte* payload,
                   uint32_t payload_size) {
            active = true;
            account_id = acct;
            from = f;
            to = t;
            attempts = 1;
            trigger_type = type;
            trigger_payload.assign(payload, payload + payload_size);
        }
        /// 暂存重试期间到达的后续帧。超上限丢弃并返回 false (宁缺勿乱)。
        bool stage(dztrader::FrameType type, const std::byte* payload, uint32_t payload_size) {
            if (staged_frames.size() >= kMaxStaged) {
                return false;
            }
            StagedFrame sf;
            sf.type = type;
            sf.payload.assign(payload, payload + payload_size);
            staged_frames.push_back(std::move(sf));
            return true;
        }
        void clear() {
            active = false;
            account_id.clear();
            from = 0;
            to = 0;
            attempts = 0;
            trigger_type = {};
            trigger_payload.clear();
            trigger_payload.shrink_to_fit();
            staged_frames.clear();
            staged_frames.shrink_to_fit();
        }
    };
    GapRetryState gap_retry;

    /// 终检发现 D: 各账户上次见到的 2018 三态 (Offline/LoggingIn/Ready) — 检测
    /// Offline→Ready 翻转 (td 重启复用 seq 吞新事件的自愈) 用。初始无记录 = 未知。
    std::unordered_map<std::string, dztrader::AccountState> account_status_states;

    // ── 定时器区 ────────────────────────────────────────────
    // 用户定时器与 SDK 内部任务(预加载随机延迟)共用单堆:
    // 热路径(dz_wait/dz_next_event)只做 empty()/top()/pop()，
    // 调度与取消为冷路径; 防误删靠内部令牌与用户稳定 ID 分属不同取值空间。
    // 条目 16B 连续内存; 取消走物理移除(remove_token, O(n) 冷路径) —
    // 取消即消失, dz_wait 无幽灵唤醒; 内部替换同样物理移除(条目 ≤2)。
    dztrader::TimerHeap timers;

    /// 用户定时器注册表: 稳定 ID -> 状态。堆条目只存 {deadline, 稳定 ID}，
    /// 取消 = 删注册表(懒删除); 重排 = 推新堆条目(旧条目已弹出)。
    struct UserTimerEntry {
        enum class Kind : uint8_t { After, Every, AtOnce, Daily };
        Kind kind = Kind::After;
        int32_t time_of_day_ms = 0;            ///< AtOnce/Daily: 距午夜毫秒 (Daily 重排用)
        std::chrono::milliseconds interval{};  ///< Every: 触发间隔
        /// Every: 上次到期点 + interval 重排的基准 (漂移无关);
        /// After/AtOnce/Daily: 首次/下次到期点
        dztrader::TimerHeap::TimePoint next_deadline;
    };
    std::unordered_map<dztrader::TimerId, UserTimerEntry> user_timers;
    dztrader::TimerId next_user_timer_id = 1;

    /// SDK 内部预加载定时器参数槽: 有值 = 存活。触发时按令牌取参数执行后置空;
    /// 连续广播覆盖参数槽并物理替换堆条目 (只保留最新)。
    std::optional<dztrader::ShmPreload> internal_event_preload;
    std::optional<dztrader::ShmPreload> internal_md_preload;

    /// 本地定时器帧环形缓冲: 模拟 shm 帧布局 (dztrader::FrameHeader + dztrader::ScheduleEvent),
    /// 不写真实共享内存; 指针有效期至下一次 dz_next_event/dz_release。
    static constexpr uint32_t TIMER_FRAME_SLOTS = 32;
    struct alignas(8) TimerFrameSlot {
        dztrader::FrameHeader header;
        dztrader::ScheduleEvent payload;
    };
    static_assert(sizeof(TimerFrameSlot) == 16, "timer frame slot must be 16 bytes");
    std::array<TimerFrameSlot, TIMER_FRAME_SLOTS> timer_frames{};
    uint32_t timer_frame_head = 0;   ///< 下一个可写槽位
    uint32_t timer_frame_count = 0;  ///< 待领取帧数

    /// 缓冲满时推迟投递的触发 (稳定 ID, 保序)。领取腾槽时逐条补投, 正常路径不丢帧
    /// (定时器重排极端异常见契约 strategy §SCHEDULE);
    /// 已取消 ID 在补投时按注册表过滤 (取消语义覆盖)。
    std::vector<dztrader::TimerId> deferred_fires;

    // ── 定时器机制 (内联实现; 本头文件仅 api.cpp 消费, 与 dz_wait/dz_next_event 同 TU 便于内联) ──
    using TimerClock = dztrader::TimerHeap::Clock;

    /// 内部预加载定时器令牌 (与用户稳定 ID 分属不同取值空间:
    /// 用户 ID 从 1 单调递增, 内部令牌置第 63 位, 结构上不可混淆)
    static constexpr uint64_t INTERNAL_TOKEN_BASE = 1ull << 63;
    static constexpr uint64_t INTERNAL_TOKEN_EVENT = INTERNAL_TOKEN_BASE | 0;
    static constexpr uint64_t INTERNAL_TOKEN_MD = INTERNAL_TOKEN_BASE | 1;

    void tick_timers() {
        if (timers.empty()) {
            return;
        }
        const auto now = TimerClock::now();
        while (!timers.empty() && timers.top().deadline <= now) {
            const dztrader::TimerHeap::Node node = timers.pop();
            if (node.token == INTERNAL_TOKEN_EVENT) {
                if (internal_event_preload.has_value()) {
                    preload_event_channels(*internal_event_preload);
                    internal_event_preload.reset();
                }
                continue;  // 参数槽空: 已被清理/替换 (防御)
            }
            if (node.token == INTERNAL_TOKEN_MD) {
                if (internal_md_preload.has_value()) {
                    preload_md_channel(*internal_md_preload);
                    internal_md_preload.reset();
                }
                continue;  // 参数槽空: 已被清理/替换 (防御)
            }
            // 用户定时器: 注册表判定即为懒删除 (已取消的堆条目在此被丢弃)
            on_user_timer_fire(node.token, now);
        }
    }
    [[nodiscard]] bool has_pending_timers() const noexcept { return !timers.empty(); }
    /// 最近到期定时器的剩余等待毫秒数 (前置条件: !timers.empty())
    [[nodiscard]] uint32_t next_timer_wait_ms() const {
        // 常见路径 = 一次时钟读取 + 截断转换 + 一个分支 ([[unlikely]] 布局提示);
        // 实测 ceil<milliseconds> 比截断慢 ~2.5ns/次, 故不用 ceil 而用分支修正
        // 亚毫秒余量: 截断为 0 且未到期时返回 1ms, 避免 wait_for(0) 空转。
        const auto remaining = timers.top().deadline - TimerClock::now();
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(remaining).count();
        if (ms <= 0) [[unlikely]] {
            return remaining > TimerClock::duration::zero() ? 1u : 0u;
        }
        if (ms >= static_cast<long long>(std::numeric_limits<uint32_t>::max())) [[unlikely]] {
            return std::numeric_limits<uint32_t>::max();
        }
        return static_cast<uint32_t>(ms);
    }
    /// 取下一帧本地定时器帧 (缓冲空且无 deferred 时返回 nullptr)
    [[nodiscard]] const void* pop_timer_frame() {
        // 腾出槽位后优先补投 deferred (缓冲满时推迟的触发), 正常路径不丢帧
        while (timer_frame_count == 0 && !deferred_fires.empty()) {
            const dztrader::TimerId id = deferred_fires.front();
            deferred_fires.erase(deferred_fires.begin());
            const auto it = user_timers.find(id);
            if (it == user_timers.end()) {
                continue;  // 已取消: 取消语义覆盖, 不再投递
            }
            deliver_timer_frame(id);
            if (it->second.kind == UserTimerEntry::Kind::After ||
                it->second.kind == UserTimerEntry::Kind::AtOnce) {
                user_timers.erase(it);
            }
        }
        if (timer_frame_count == 0) {
            return nullptr;
        }
        const uint32_t idx =
            (timer_frame_head + TIMER_FRAME_SLOTS - timer_frame_count) % TIMER_FRAME_SLOTS;
        --timer_frame_count;
        return &timer_frames[idx];
    }
    void deliver_timer_frame(dztrader::TimerId timer_id) {
        auto& slot = timer_frames[timer_frame_head];
        slot.header.frame_size = sizeof(dztrader::FrameHeader) + sizeof(dztrader::ScheduleEvent);
        slot.header.frame_type = dztrader::FRAME_SCHEDULE;
        slot.header.reserved[0] = 0;
        slot.header.reserved[1] = 0;
        slot.payload.timer_id = timer_id;
        timer_frame_head = (timer_frame_head + 1) % TIMER_FRAME_SLOTS;
        ++timer_frame_count;
    }
    void on_user_timer_fire(dztrader::TimerId timer_id, dztrader::TimerHeap::TimePoint now) {
        const auto it = user_timers.find(timer_id);
        if (it == user_timers.end()) {
            return;  // 懒删除: 已取消/已触发的堆条目在此被丢弃
        }
        if (timer_frame_count >= TIMER_FRAME_SLOTS) {
            // 缓冲满: 推迟投递 (领取腾槽时补投), 一次性保持注册表直到真正投递。
            // 周期/每日先重排后入 deferred: rearm 极端异常 (如 OOM) 时该次触发丢失,
            // 且该定时器可能停止触发 (dz_next_event 诊断, 见契约 strategy §SCHEDULE)。
            if (it->second.kind != UserTimerEntry::Kind::After &&
                it->second.kind != UserTimerEntry::Kind::AtOnce) {
                rearm_user_timer(it, now);
            }
            deferred_fires.push_back(timer_id);
            return;
        }
        deliver_timer_frame(timer_id);
        if (it->second.kind == UserTimerEntry::Kind::After ||
            it->second.kind == UserTimerEntry::Kind::AtOnce) {
            user_timers.erase(it);
            return;
        }
        rearm_user_timer(it, now);
    }
    void rearm_user_timer(std::unordered_map<dztrader::TimerId, UserTimerEntry>::iterator it,
                          dztrader::TimerHeap::TimePoint now) {
        UserTimerEntry& entry = it->second;
        const dztrader::TimerId id = it->first;
        if (entry.kind == UserTimerEntry::Kind::Every) {
            // 到期点 + interval 重排 (不漂移); 停滞期间错过的整周期不补触发
            entry.next_deadline += entry.interval;
            if (entry.next_deadline <= now) {
                entry.next_deadline = now + entry.interval;
            }
            timers.push(entry.next_deadline, id);
            return;
        }
        // Daily: 每次触发按 wall clock 重算次日 (自动适应时区/夏令时)。
        // 触发时刻可能因时钟/定时器粒度略早于目标毫秒, 此时 next_time_of_day_delay
        // 会返回一个很小的正数; 若直接采用, 同一天会再次触发。触发后至少排到次日。
        auto delay = dztrader::next_time_of_day_delay(entry.time_of_day_ms);
        if (delay < std::chrono::hours(12)) {
            delay += std::chrono::hours(24);
        }
        entry.next_deadline = now + delay;
        timers.push(entry.next_deadline, id);
    }
    dztrader::TimerId schedule_user_timer(UserTimerEntry entry) {
        const dztrader::TimerId id = next_user_timer_id++;
        if (id >= (1ull << 62)) {
            // 与内部令牌空间 (第 63 位) 的隔离守卫; 实际不可达 (需 2^62 次调度)
            --next_user_timer_id;
            throw dztrader::Exception(dztrader::ErrorCode::Internal, "timer id space exhausted");
        }
        timers.push(entry.next_deadline, id);
        user_timers.emplace(id, std::move(entry));
        return id;
    }
    bool cancel_user_timer(dztrader::TimerId timer_id) {
        const auto it = user_timers.find(timer_id);
        if (it == user_timers.end()) {
            return false;
        }
        // 物理移除堆条目 (O(n) 冷路径, 平坦内存线性扫描): 取消即消失,
        // dz_wait 不会被残留条目幽灵唤醒; 堆性质由 remove_token 保证
        timers.remove_token(timer_id);
        user_timers.erase(it);
        return true;
    }
    void cancel_all_user_timers() {
        // 单遍过滤重建 (O(n) 冷路径): 移除全部用户条目, 内部令牌保留
        timers.remove_tokens_below(INTERNAL_TOKEN_BASE);
        user_timers.clear();
        deferred_fires.clear();
        timer_frame_head = 0;
        timer_frame_count = 0;
    }
    /// 内部任务排期 (替换语义: 物理移除旧条目后重排; 参数已写入对应槽)
    void schedule_internal_preload(uint64_t token, std::chrono::milliseconds delay) {
        // 替换语义: 物理移除旧条目 (内部条目 ≤2, 冷路径 O(n)) 后按新随机延迟重排
        timers.remove_token(token);
        timers.push(TimerClock::now() + delay, token);
    }
    /// SHUTDOWN 时 SDK 内部资源清理 (可扩展: 将来新增清理动作在此追加)
    void internal_cleanup_on_shutdown() {
        // 当前动作: 取消内部预加载定时器 + 清本地定时器帧缓冲与推迟投递队列。
        // 用户定时器不动 (由用户随进程退出自然消亡); 将来新增清理动作在此追加。
        internal_event_preload.reset();
        internal_md_preload.reset();
        timers.remove_token(INTERNAL_TOKEN_EVENT);
        timers.remove_token(INTERNAL_TOKEN_MD);
        deferred_fires.clear();
        timer_frame_head = 0;
        timer_frame_count = 0;
    }

private:
    /// 事件通道预加载 (reader + writer 半边, 对齐 md/td on_event_shm_timer 三件套)
    void preload_event_channels(const dztrader::ShmPreload& params) {
        try {
            if (params.pages > 0) {
                event_reader.prefetch_pages(params.pages);
            }
            if (params.bytes > 0) {
                event_reader.prefetch_for_bytes(params.bytes);
            }
            event_reader.release_old_pages();

            if (params.pages > 0) {
                event_writer.prefetch_pages(params.pages);
            }
            if (params.bytes > 0) {
                event_writer.prefetch_for_bytes(params.bytes);
            }
            event_writer.close_old_pages();
        } catch (const dztrader::Exception& e) {
            std::cerr << (std::string("event channel preload failed: ") + e.what()) << '\n';
        } catch (const std::exception& e) {
            std::cerr << (std::string("event channel preload failed: ") + e.what()) << '\n';
        } catch (...) {
            std::cerr << "event channel preload failed: unknown exception" << '\n';
        }
    }

    /// 行情通道预加载 (策略为纯 reader, 仅 reader 半边)
    void preload_md_channel(const dztrader::ShmPreload& params) {
        try {
            if (params.pages > 0) {
                md_reader.prefetch_pages(params.pages);
            }
            if (params.bytes > 0) {
                md_reader.prefetch_for_bytes(params.bytes);
            }
            md_reader.release_old_pages();
        } catch (const dztrader::Exception& e) {
            std::cerr << (std::string("md channel preload failed: ") + e.what()) << '\n';
        } catch (const std::exception& e) {
            std::cerr << (std::string("md channel preload failed: ") + e.what()) << '\n';
        } catch (...) {
            std::cerr << "md channel preload failed: unknown exception" << '\n';
        }
    }

    static std::string checked_md_source_name(const std::string& name) {
        if (name.empty()) {
            throw dztrader::Exception(dztrader::ErrorCode::MdSourceNotConfigured,
                                      "DZTRADER_MD_SOURCE is empty");
        }
        if (name.size() >= sizeof(dztrader::InstanceId)) {
            throw dztrader::Exception(dztrader::ErrorCode::InvalidParam,
                                      "market source name too long (max 63)");
        }
        for (char c : name) {
            if (c == '/' || c == '\\' || (static_cast<unsigned char>(c) < 0x20)) {
                throw dztrader::Exception(dztrader::ErrorCode::InvalidParam,
                                          "market source name contains invalid character");
            }
        }
        return name;
    }

    static std::string default_md_source() {
        auto value = dztrader::env::get("DZTRADER_MD_SOURCE");
        if (!value || value->empty()) {
            throw dztrader::Exception(dztrader::ErrorCode::MdSourceNotConfigured,
                                      "DZTRADER_MD_SOURCE is not set");
        }
        return *value;
    }

    /// 策略身份（契约 strategy 身份边界）：主进程注入 DZTRADER_STRATEGY_ID 时优先使用，
    /// 缺省回落可执行文件 stem（既有 C++ 策略行为不变）。
    static std::string default_strategy_id() {
        auto value = dztrader::env::get("DZTRADER_STRATEGY_ID");
        if (value && !value->empty()) {
            return *value;
        }
        return dztrader::this_process::exe_stem();
    }

    /// 策略目录（契约 strategy 身份边界）：主进程注入 DZTRADER_STRATEGY_HOME 时优先使用，
    /// 缺省回落可执行文件目录（尾分隔符由主构造器统一补齐）。
    static std::optional<std::string> default_strategy_home() {
        auto value = dztrader::env::get("DZTRADER_STRATEGY_HOME");
        if (value && !value->empty()) {
            return *value;
        }
        return std::nullopt;
    }
};

}  // namespace dztrader

#endif  // DZTRADER_STRATEGY_API_STRATEGY_CONTEXT_H_
