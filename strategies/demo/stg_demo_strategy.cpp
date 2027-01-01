#include "stg_demo_strategy.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <iostream>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <vector>

namespace dztrader::demo {

namespace {

/// UI 输出格式: 中文自然句 / 对齐帮助列表; 无 [tag] 前缀、无 key=value、
/// 无英文枚举括号。OUTPUT_UI 无固定 schema, 文本格式由策略自行约定;
/// 中文句首锚点 (如「委托回报：」「策略身份：」) 供测试/冒烟机器断言。

constexpr std::string_view kOrderUsage = "order <账户> <合约> <价格> <手数> [买|卖]";

/// 行情源名: SDK 不提供查询 API; master 注入 DZTRADER_MD_SOURCE,
/// dz_init 成功即保证已注入且非空 (缺失/为空返回 dztrader::ErrorCode::MdSourceNotConfigured)。
const char* md_source_name() {
    const char* const value = std::getenv("DZTRADER_MD_SOURCE");
    return value != nullptr ? value : "";
}

/// 空白分词: 连续空白折叠, 无引号/转义 (UI_INPUT 文本命令语法)
std::vector<std::string_view> split_ws(std::string_view text) {
    std::vector<std::string_view> tokens;
    std::size_t i = 0;
    while (i < text.size()) {
        while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i])) != 0) {
            ++i;
        }
        if (i >= text.size()) {
            break;
        }
        const std::size_t start = i;
        while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i])) == 0) {
            ++i;
        }
        tokens.push_back(text.substr(start, i - start));
    }
    return tokens;
}

bool parse_double(std::string_view text, double& out) {
    const char* first = text.data();
    const char* last = text.data() + text.size();
    const auto result = std::from_chars(first, last, out);
    return result.ec == std::errc{} && result.ptr == last && std::isfinite(out);
}

bool parse_int64(std::string_view text, int64_t& out) {
    const char* first = text.data();
    const char* last = text.data() + text.size();
    const auto result = std::from_chars(first, last, out);
    return result.ec == std::errc{} && result.ptr == last;
}

/// 正整数 (md dump 的条数参数)
bool parse_positive_size(std::string_view text, std::size_t& out) {
    int64_t value = 0;
    if (!parse_int64(text, value) || value <= 0) {
        return false;
    }
    out = static_cast<std::size_t>(value);
    return true;
}

/// 顿号连接 (instruments 列表输出)
std::string join_list(const std::vector<std::string>& parts) {
    std::string joined;
    for (const auto& part : parts) {
        if (!joined.empty()) {
            joined += "、";
        }
        joined += part;
    }
    return joined;
}

std::vector<std::string> to_strings(std::span<const std::string_view> views) {
    std::vector<std::string> strings;
    strings.reserve(views.size());
    for (const std::string_view view : views) {
        strings.emplace_back(view);
    }
    return strings;
}

/// std::string 容器 -> C 接口用的 c_str 指针数组 (strings 须存活到调用结束)
std::vector<const char*> to_c_strs(const std::vector<std::string>& strings) {
    std::vector<const char*> pointers;
    pointers.reserve(strings.size());
    for (const auto& string : strings) {
        pointers.push_back(string.c_str());
    }
    return pointers;
}

std::string format_time(dztrader::Time time, dztrader::Subseconds subseconds) {
    // 时间字段异常 (负值) 归一为 0, 保证输出格式确定 (演示工具不做时间校验)
    const int32_t raw_time = time.seconds_since_midnight();
    const int32_t secs = raw_time > 0 ? raw_time : 0;
    const int32_t micros = subseconds > 0 ? subseconds : 0;
    return std::format("{:02d}:{:02d}:{:02d}.{:06d}", secs / 3600, secs % 3600 / 60, secs % 60,
                       micros);
}

std::string format_date(dztrader::Date date) {
    if (!date.is_valid()) {
        return "-";  // 0 = 无有效交易日 (Offline/兜底应答)
    }
    const std::chrono::year_month_day ymd{
        std::chrono::sys_days{std::chrono::days{date.days_since_epoch()}}};
    return std::format("{:04d}-{:02d}-{:02d}", static_cast<int>(ymd.year()),
                       static_cast<unsigned>(ymd.month()), static_cast<unsigned>(ymd.day()));
}

/// 固定 2 位小数 + 千分位分组 (locale 无关: std::format 默认 C locale, 再手工插逗号)
std::string format_grouped2(double value) {
    const std::string fixed = std::format("{:.2f}", value);
    const bool negative = !fixed.empty() && fixed.front() == '-';
    const std::string_view body =
        negative ? std::string_view(fixed).substr(1) : std::string_view(fixed);
    const std::size_t dot = body.find('.');
    const std::string_view integer = dot == std::string_view::npos ? body : body.substr(0, dot);
    const std::string_view fraction =
        dot == std::string_view::npos ? std::string_view{} : body.substr(dot);
    std::string grouped;
    grouped.reserve(fixed.size() + integer.size() / 3 + 1);
    if (negative) {
        grouped += '-';
    }
    const std::size_t head = integer.size() % 3;
    for (std::size_t i = 0; i < integer.size(); ++i) {
        if (i != 0 && i >= head && (i - head) % 3 == 0) {
            grouped += ',';
        }
        grouped += integer[i];
    }
    grouped += fraction;
    return grouped;
}

/// 委托/成交/下单句方向词
const char* direction_name(dztrader::Direction direction) {
    switch (direction) {
        case dztrader::Direction::Long:
            return "买入";
        case dztrader::Direction::Short:
            return "卖出";
        default:
            return "净";
    }
}

/// 持仓信息方向词
const char* position_direction_name(dztrader::Direction direction) {
    switch (direction) {
        case dztrader::Direction::Long:
            return "多";
        case dztrader::Direction::Short:
            return "空";
        default:
            return "净";
    }
}

const char* position_effect_name(dztrader::PositionEffect effect) {
    switch (effect) {
        case dztrader::PositionEffect::Open:
            return "开仓";
        case dztrader::PositionEffect::Close:
            return "平仓";
        case dztrader::PositionEffect::CloseToday:
            return "平今";
        case dztrader::PositionEffect::CloseYesterday:
            return "平昨";
        default:
            return "自动";
    }
}

const char* order_status_name(dztrader::OrderStatus status) {
    switch (status) {
        case dztrader::OrderStatus::Submitting:
            return "已提交";
        case dztrader::OrderStatus::NotTraded:
            return "未成交";
        case dztrader::OrderStatus::PartTraded:
            return "部分成交";
        case dztrader::OrderStatus::AllTraded:
            return "已全部成交";
        case dztrader::OrderStatus::Cancelled:
            return "已撤销";
        case dztrader::OrderStatus::Rejected:
            return "已拒单";
        default:
            return "未知";
    }
}

const char* price_type_name(dztrader::PriceType price_type) {
    switch (price_type) {
        case dztrader::PriceType::Limit:
            return "限价";
        case dztrader::PriceType::Market:
            return "市价";
        case dztrader::PriceType::Stop:
            return "止损";
        case dztrader::PriceType::Fak:
            return "FAK";
        case dztrader::PriceType::Fok:
            return "FOK";
        case dztrader::PriceType::Rfq:
            return "询价";
        default:
            return "未知";
    }
}

const char* account_state_name(dztrader::AccountState state) {
    switch (state) {
        case dztrader::AccountState::Offline:
            return "离线";
        case dztrader::AccountState::LoggingIn:
            return "登录中";
        case dztrader::AccountState::Ready:
            return "就绪";
        default:
            return "未知";
    }
}

/// tick 输出的时间正序键 (日期 + 当日秒 + 微秒)
auto tick_time_key(const dztrader::Tick& tick) {
    return std::tuple{tick.date, tick.time, tick.subseconds};
}

/// 价格格式化: CTP 行情无值/无效档位用 DBL_MAX 哨兵透传 (md_spi 注释: 由消费者处理),
/// 演示输出归一为 "-", 避免 300+ 位数字撑爆一行并干扰 dump 可读性
std::string format_price(double price) {
    if (!std::isfinite(price) || std::fabs(price) >= std::numeric_limits<double>::max() / 2.0) {
        return "-";
    }
    return std::format("{:.3f}", price);
}

std::string format_tick_line(const dztrader::Tick& tick) {
    return std::format("行情 {} 时间 {} 最新价 {} 成交量 {} 买一 {}/{} 卖一 {}/{} 持仓量 {}",
                       tick.instrument_id, format_time(tick.time, tick.subseconds),
                       format_price(tick.last_price), tick.volume, format_price(tick.bid_price[0]),
                       tick.bid_volume[0], format_price(tick.ask_price[0]), tick.ask_volume[0],
                       tick.open_interest);
}

/// 显示宽度: ASCII 1 列、非 ASCII 2 列 (UTF-8 按码点计)
std::size_t display_width(std::string_view text) {
    std::size_t width = 0;
    for (const char ch : text) {
        const unsigned char byte = static_cast<unsigned char>(ch);
        if ((byte & 0xC0) == 0x80) {
            continue;  // UTF-8 续字节不属于新码点
        }
        width += byte < 0x80 ? std::size_t{1} : std::size_t{2};
    }
    return width;
}

/// help 对齐行: `"  " + command` 补空格到 39 显示列 (超宽不补), 再拼 `"  " + desc`
std::string format_help_line(std::string_view command, std::string_view description) {
    constexpr std::size_t kCommandWidth = 39;
    std::string line = "  ";
    line += command;
    const std::size_t width = display_width(line);
    if (width < kCommandWidth) {
        line.append(kCommandWidth - width, ' ');
    }
    line += "  ";
    line += description;
    return line;
}

}  // namespace

void DemoStrategy::on_start(dztrader::Context* ctx) {
    ctx_ = ctx;
    emit_line(std::format(
        "策略就绪：策略 ID {}，行情源 {}，SDK 版本 {}，策略目录 {}，输入 help 查看命令列表",
        dz_strategy_id(ctx), md_source_name(), dz_version_string(), dz_strategy_home(ctx)));
}

void DemoStrategy::on_stop() {
    if (ctx_ == nullptr) {
        return;
    }
    emit_line(std::format("策略已停止：策略 ID {}，原因：{}", dz_strategy_id(ctx_),
                          quit_ ? "主动退出" : "收到停止指令"));
}

void DemoStrategy::on_ui_input(std::string_view data) { handle_command(data); }

void DemoStrategy::on_tick(const dztrader::Tick& tick) {
    const auto it = tick_cache_.find(std::string_view(tick.instrument_id));
    if (it == tick_cache_.end()) {
        return;  // 未订阅合约的 tick 不缓存 (缓存 key 集合 = 订阅集合)
    }
    auto& cache = it->second;
    cache.push_back(tick);  // 回调参数仅本次回调有效, 必须拷贝
    if (cache.size() > kTickCacheCapacity) {
        cache.pop_front();
    }
}

void DemoStrategy::on_order_report(const dztrader::OrderReport& report) {
    const std::string_view remark(report.remark);
    const std::string id_note =
        remark.empty() ? std::format("（委托号 {}）", report.order_id)
                       : std::format("（委托号 {}，备注：{}）", report.order_id, remark);
    emit_line(std::format("委托回报：账户 {} 合约 {} {}{} {:.3f}，{}/{} 手{}", report.account_id,
                          report.instrument_id, direction_name(report.direction),
                          price_type_name(report.price_type), report.price, report.volume_traded,
                          report.volume, order_status_name(report.status)) +
              id_note);
}

void DemoStrategy::on_trade_report(const dztrader::TradeReport& report) {
    emit_line(
        std::format("成交回报：账户 {} 合约 {} {}{} {} 手，成交价 {:.3f}（成交号 {}，委托号 {}）",
                    report.account_id, report.instrument_id, direction_name(report.direction),
                    position_effect_name(report.position_effect), report.volume, report.price,
                    report.trade_id, report.order_id));
}

void DemoStrategy::on_position_info(const dztrader::PositionInfo& info) {
    emit_line(std::format("持仓信息：账户 {} 合约 {} 持仓方向 {}，{} 手，冻结 {} 手，均价 {:.3f}",
                          info.account_id, info.instrument_id,
                          position_direction_name(info.direction), info.volume, info.frozen_volume,
                          info.price));
}

void DemoStrategy::on_trading_account(const dztrader::TradingAccount& account) {
    emit_line(std::format("账户 {} 资金：权益 {}，可用 {}，冻结 {}，保证金 {}，手续费 {}",
                          account.account_id, format_grouped2(account.balance),
                          format_grouped2(account.available), format_grouped2(account.frozen),
                          format_grouped2(account.margin), format_grouped2(account.commission)));
}

void DemoStrategy::on_account_status(const dztrader::AccountStatus& status) {
    const std::string_view gateway(status.gateway_name);
    const std::string_view gateway_text = gateway.empty() ? std::string_view("-") : gateway;
    emit_line(std::format("账户状态：账户 {}，来源 {}，状态 {}，交易日 {}", status.account_id,
                          gateway_text, account_state_name(status.state),
                          format_date(status.date)));
}

void DemoStrategy::on_error(dztrader::ErrorCode errcode, std::string_view message) {
    if (ctx_ == nullptr) {
        // dz_init 失败时引擎在 on_start 之前调用 on_error: 无会话即无 UI 通道,
        // 写 stderr (英文) 保留唯一错误信息, 由 master 捕获转发进日志, 否则进程只剩退出码。
        std::cerr << std::format("strategy init failed | code={} message=\"{}\"",
                                 static_cast<int>(errcode), message)
                  << '\n';
        return;
    }
    emit_line(std::format("引擎回调异常：{}（错误码 {}）", message, static_cast<int>(errcode)));
}

void DemoStrategy::handle_command(std::string_view input) {
    if (ctx_ == nullptr) {
        return;
    }
    const std::vector<std::string_view> tokens = split_ws(input);
    if (tokens.empty()) {
        emit_line("空命令：输入 help 查看命令列表");
        return;
    }
    const std::string_view cmd = tokens.front();
    const std::span<const std::string_view> args(tokens.data() + 1, tokens.size() - 1);
    if (cmd == "help") {
        cmd_help(args);
    } else if (cmd == "info") {
        cmd_info(args);
    } else if (cmd == "md") {
        cmd_md(args);
    } else if (cmd == "order") {
        cmd_order(args);
    } else if (cmd == "cancel") {
        cmd_cancel(args);
    } else if (cmd == "account") {
        cmd_account(args);
    } else if (cmd == "quit") {
        cmd_quit(args);
    } else {
        emit_line(std::format("未知命令：{}，输入 help 查看命令列表", cmd));
    }
}

void DemoStrategy::cmd_help(std::span<const std::string_view> args) {
    if (emit_error_on_extra_args("help", args)) {
        return;
    }
    struct HelpEntry {
        std::string_view command;
        std::string_view description;
    };
    static constexpr HelpEntry kHelpEntries[] = {
        {"help", "显示本帮助"},
        {"info", "显示策略身份与运行环境"},
        {"md list", "查看当前订阅合约"},
        {"md add <合约...>", "订阅合约"},
        {"md del <合约...>", "退订合约并清空行情缓存"},
        {"md dump [n]", "查看缓存行情（每合约最多 n 条，时间正序）"},
        {"order <账户> <合约> <价格> <手数> [买|卖]", "下限价开仓单"},
        {"cancel <账户> <订单ID>", "撤单"},
        {"account [账户]", "查询账户登录状态（不填为全部账户）"},
        {"quit", "退出策略"},
    };
    std::string text = "可用命令：";
    for (const HelpEntry& entry : kHelpEntries) {
        text += '\n';
        text += format_help_line(entry.command, entry.description);
    }
    emit_line(text);  // help 单帧多行
}

void DemoStrategy::cmd_info(std::span<const std::string_view> args) {
    if (emit_error_on_extra_args("info", args)) {
        return;
    }
    emit_line(std::format("策略身份：策略 ID {}，行情源 {}，SDK 版本 {}，策略目录 {}",
                          dz_strategy_id(ctx_), md_source_name(), dz_version_string(),
                          dz_strategy_home(ctx_)));
}

void DemoStrategy::cmd_md(std::span<const std::string_view> args) {
    if (args.empty()) {
        emit_line("缺少子命令：md，用法 md add|del|list|dump");
        return;
    }
    const std::string_view sub = args.front();
    const std::span<const std::string_view> rest = args.subspan(1);
    if (sub == "add") {
        md_subscribe(rest, true);
        return;
    }
    if (sub == "del") {
        md_subscribe(rest, false);
        return;
    }
    if (sub == "list") {
        if (emit_error_on_extra_args("md list", rest)) {
            return;
        }
        emit_md_list();
        return;
    }
    if (sub == "dump") {
        if (rest.size() > 1) {
            emit_line("参数过多：md dump，用法 md dump [n]");
            return;
        }
        std::size_t limit = 0;
        if (!rest.empty() && !parse_positive_size(rest.front(), limit)) {
            emit_line(std::format("条数必须为正整数：{}", rest.front()));
            return;
        }
        emit_md_dump(limit);
        return;
    }
    emit_line(std::format("未知子命令：{}，md 仅支持 add、del、list、dump", sub));
}

void DemoStrategy::md_subscribe(std::span<const std::string_view> views, bool add) {
    const std::string_view action = add ? "add" : "del";
    const std::string cmd = std::format("md {}", action);
    if (views.empty()) {
        emit_line(std::format("缺少合约代码：{} 需要至少一个合约", cmd));
        return;
    }
    const std::vector<std::string> instruments = to_strings(views);
    const std::vector<const char*> pointers = to_c_strs(instruments);
    const auto count = static_cast<uint32_t>(pointers.size());
    const bool ok = add ? dz_subscribe(ctx_, pointers.data(), count, false)
                        : dz_unsubscribe(ctx_, pointers.data(), count);
    if (!ok) {
        emit_line(std::format("{}：{}（错误码 {}：{}）", add ? "订阅失败" : "退订失败",
                              join_list(instruments), static_cast<int>(dz_errcode()), dz_errmsg()));
        return;
    }
    for (const auto& instrument : instruments) {
        if (add) {
            tick_cache_.try_emplace(instrument);
        } else {
            tick_cache_.erase(instrument);
        }
    }
    emit_line(std::format("{}：{}（共 {} 个合约）", add ? "订阅请求已发送" : "退订请求已发送",
                          join_list(instruments), instruments.size()));
}

void DemoStrategy::cmd_order(std::span<const std::string_view> args) {
    if (args.size() != 4 && args.size() != 5) {
        emit_line(std::format("参数错误：order 用法 {}", kOrderUsage));
        return;
    }
    const std::string account(args[0]);
    const std::string instrument(args[1]);
    double price = 0.0;
    if (!parse_double(args[2], price)) {
        emit_line(std::format("价格必须为数字：{}", args[2]));
        return;
    }
    int64_t volume = 0;
    if (!parse_int64(args[3], volume) || volume <= 0 || volume > INT32_MAX) {
        emit_line(std::format("手数必须为正整数：{}", args[3]));
        return;
    }
    dztrader::Direction direction = dztrader::Direction::Long;
    if (args.size() == 5) {
        if (args[4] == "买" || args[4] == "long") {
            direction = dztrader::Direction::Long;
        } else if (args[4] == "卖" || args[4] == "short") {
            direction = dztrader::Direction::Short;
        } else {
            emit_line(std::format("方向必须为买或卖：{}", args[4]));
            return;
        }
    }
    const dztrader::OrderId order_id = dz_place_order(
        ctx_, account.c_str(), instrument.c_str(), static_cast<int8_t>(direction),
        static_cast<int8_t>(dztrader::PriceType::Limit), price,
        static_cast<dztrader::Volume>(volume), static_cast<int8_t>(dztrader::PositionEffect::Open));
    if (order_id < 0) {
        emit_line(std::format("下单失败：账户 {} 合约 {}（错误码 {}：{}）", account, instrument,
                              static_cast<int>(dz_errcode()), dz_errmsg()));
        return;
    }
    emit_line(std::format("开仓限价单已发送：账户 {} 合约 {} {} {} 手，价格 {:.3f}（委托号 {}）",
                          account, instrument, direction_name(direction), volume, price, order_id));
}

void DemoStrategy::cmd_cancel(std::span<const std::string_view> args) {
    if (args.size() != 2) {
        emit_line("参数错误：cancel 用法 cancel <账户> <订单ID>");
        return;
    }
    const std::string account(args[0]);
    int64_t order_id = 0;
    if (!parse_int64(args[1], order_id) || order_id < 0) {
        emit_line(std::format("订单ID 必须为非负整数：{}", args[1]));
        return;
    }
    if (!dz_cancel_order(ctx_, account.c_str(), static_cast<dztrader::OrderId>(order_id))) {
        emit_line(std::format("撤单失败：账户 {} 委托号 {}（错误码 {}：{}）", account, order_id,
                              static_cast<int>(dz_errcode()), dz_errmsg()));
        return;
    }
    emit_line(std::format("撤单请求已发送：账户 {}，委托号 {}", account, order_id));
}

void DemoStrategy::cmd_account(std::span<const std::string_view> args) {
    if (args.size() > 1) {
        emit_line("参数错误：account 用法 account [账户]");
        return;
    }
    const std::string account = args.empty() ? std::string{} : std::string(args.front());
    if (!dz_query_account_status(ctx_, account.empty() ? nullptr : account.c_str())) {
        const std::string target =
            account.empty() ? std::string("全部账户") : std::format("账户 {}", account);
        emit_line(std::format("查询账户状态失败：{}（错误码 {}：{}）", target,
                              static_cast<int>(dz_errcode()), dz_errmsg()));
        return;
    }
    emit_line(account.empty() ? std::string("账户状态查询已发送：全部账户")
                              : std::format("账户状态查询已发送：账户 {}", account));
}

void DemoStrategy::cmd_quit(std::span<const std::string_view> args) {
    if (emit_error_on_extra_args("quit", args)) {
        return;
    }
    emit_line("策略将退出");
    quit_ = true;  // 引擎每批事件泵后探测 should_exit, 进程以 exit 0 收尾
}

bool DemoStrategy::emit_error_on_extra_args(std::string_view cmd,
                                            std::span<const std::string_view> args) {
    if (args.empty()) {
        return false;
    }
    emit_line(std::format("命令不接受参数：{}", cmd));
    return true;
}

void DemoStrategy::emit_line(std::string_view line) {
    if (ctx_ == nullptr) {
        return;
    }
    const std::string text(line);  // dz_output_ui 要求 NUL 结尾
    if (!dz_output_ui(ctx_, text.c_str())) {
        // 演示工具不中断命令处理; 诊断写 stderr (英文, 符合日志文本规则)。
        // 注意: 超页截断由 SDK 按契约处理且返回 true, 不会走到这里。
        std::cerr << std::format("ui output failed | errcode={} message=\"{}\"",
                                 static_cast<int>(dz_errcode()), dz_errmsg())
                  << '\n';
    }
}

void DemoStrategy::emit_md_list() {
    std::vector<std::string> instruments;
    instruments.reserve(tick_cache_.size());
    for (const auto& [instrument, cache] : tick_cache_) {
        instruments.push_back(instrument);
    }
    emit_line(std::format("当前订阅合约（共 {} 个）：{}", instruments.size(),
                          instruments.empty() ? "无" : join_list(instruments)));
}

void DemoStrategy::emit_md_dump(std::size_t limit) {
    std::vector<std::string> instruments;
    instruments.reserve(tick_cache_.size());
    std::size_t total = 0;
    for (const auto& [instrument, cache] : tick_cache_) {
        instruments.push_back(instrument);
        total += (limit > 0 && cache.size() > limit) ? limit : cache.size();
    }
    const std::string instrument_text = instruments.empty() ? "无" : join_list(instruments);
    // 每合约内按 (date,time,subseconds) 时间正序输出; limit>0 时取每合约最近 limit 条
    std::string text =
        limit == 0 ? std::format("缓存行情（共 {} 条，每合约时间正序）：{}", total, instrument_text)
                   : std::format("缓存行情（每合约最多 {} 条，共 {} 条，每合约时间正序）：{}",
                                 limit, total, instrument_text);
    for (const auto& entry : tick_cache_) {
        const std::deque<dztrader::Tick>& cache = entry.second;
        if (cache.empty()) {
            continue;
        }
        std::vector<const dztrader::Tick*> sorted;
        sorted.reserve(cache.size());
        for (const dztrader::Tick& tick : cache) {
            sorted.push_back(&tick);
        }
        // 排序键 = (交易日 date, 当日秒 time, 微秒): 缓存的"时间正序"定义。夜盘 tick 的
        // date 为次一交易日, 故跨夜盘时按交易日内时间排序 (21:00 早于次日 09:00 的自然
        // 日历序不在此键语义内) —— 演示输出以交易日视角为准。
        std::stable_sort(sorted.begin(), sorted.end(),
                         [](const dztrader::Tick* lhs, const dztrader::Tick* rhs) {
                             return tick_time_key(*lhs) < tick_time_key(*rhs);
                         });
        const std::size_t begin = (limit > 0 && sorted.size() > limit) ? sorted.size() - limit : 0;
        for (std::size_t i = begin; i < sorted.size(); ++i) {
            text += '\n';
            text += format_tick_line(*sorted[i]);
        }
    }
    emit_line(text);  // md dump 单帧多行: 头部一行 + 每 tick 一行
}

}  // namespace dztrader::demo
