/**
 * @file dz_live_cli.cpp
 * @brief
 * 实机验证用的帧注入工具（#561）：向事件通道写下单/撤单/账户就绪请求，或查一个合约的实时行情。
 *
 * **这是验证工具，不是生产进程。** 它绕过策略 SDK 的上下文/引擎，直接把契约帧写进 event
 * 通道——td 网关看到的东西与策略下单时**完全一样**（同帧类型、同 payload、同
 * `notify_subscribers`）。用途只有一个：在「td 网关 → 柜台」这一段做真机验证时，不必为
 * 每一张票现写一次性探针（#553 实测时为下单与行情各写了一个，链接试错 4 轮）。
 *
 * 子命令:
 *   place  <account> <instrument> <price> <volume> [long|short]   写 TD_ORDER_REQ，打印 order_id
 *   cancel <account> <order_id>                                   写 TD_ORDER_CANCEL_REQ
 *   quote  <instrument>                                           查一个合约的最新价/涨跌停
 *   account-ready <account> <YYYY-MM-DD> <gateway>                写 ACCOUNT_STATUS Ready 帧
 *
 * account-ready 面向隔离验证栈: 注入 ACCOUNT_STATUS Ready 帧，使 dzweb 的在线账户集合
 * 包含该 (account, 交易日, gateway)。真实栈的 Ready 由 td 网关登录链推送；本命令不是
 * 生产替代，也不改变生产路径。
 *
 * 前置:
 *   - `DZTRADER_HOME` 指向**正在运行的栈**（event 通道由 master 创建；open_only 失败即提示）
 *   - 栈里 td 网关已对该账户 Ready（否则 td 记 `no_session` / 未就绪拒单）
 *   - quote 需要行情凭据（`--md-user/--md-password/--md-front` 或环境变量），
 *     因为行情 API 的登录不走 DZTRADER_HOME 里的配置
 *
 * 退出码: 0=已写入/已取得行情; 2=用法错误; 3=连不上事件通道; 4=写帧失败; 5=行情超时
 */
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>

#include <ThostFtdcMdApi.h>

#include <dztrader/core/core_data_type.h>
#include <dztrader/core/core_struct.h>
#include <dztrader/core/path.h>
#include <dztrader/date_time/date.h>
#include <dztrader/shm/channel_meta.h>
#include <dztrader/shm/order_id_meta.h>
#include <dztrader/shm/writer.h>
#include <dztrader/structs.h>

#include "tools/live_frame_build.h"

namespace {

constexpr int kExitUsage = 2;
constexpr int kExitNoChannel = 3;
constexpr int kExitWriteFailed = 4;
constexpr int kExitQuoteTimeout = 5;

void usage() {
    std::fprintf(stderr,
                 "dz_live_cli — verify-tool: write contract frames into the running stack\n"
                 "\n"
                 "usage:\n"
                 "  dz_live_cli place  <account> <instrument> <price> <volume> [long|short]\n"
                 "  dz_live_cli cancel <account> <order_id>\n"
                 "  dz_live_cli quote  <instrument> [--md-user U --md-password P "
                 "--md-broker B --md-front tcp://host:port]\n"
                 "  dz_live_cli account-ready <account> <YYYY-MM-DD> <gateway>\n"
                 "\n"
                 "account-ready (verify tool): injects an ACCOUNT_STATUS Ready frame into\n"
                 "an isolated verify stack so dzweb sees the account online; on a real stack\n"
                 "Ready is pushed by the td gateway login chain. It is not a production\n"
                 "replacement and does not change the production path.\n"
                 "\n"
                 "env:\n"
                 "  DZTRADER_HOME   must point at the running stack home (required)\n"
                 "  DZ_MD_USER / DZ_MD_PASSWORD / DZ_MD_BROKER / DZ_MD_FRONT  (quote only)\n"
                 "\n"
                 "exit: 0 ok, 2 usage, 3 event channel unavailable, 4 write failed, "
                 "5 quote timeout\n");
}

/// 环境变量取值；未设置返回空串。
std::string env_or_empty(const char* key) {
    const char* v = std::getenv(key);
    return v == nullptr ? std::string{} : std::string{v};
}

/// 打开事件通道 writer。失败返回 nullopt 并打印原因（区分「没设 home」与「栈没起」）。
struct EventWriter {
    std::shared_ptr<dztrader::shm::ChannelMeta> meta;
    dztrader::shm::MultiWriter writer;
};

std::optional<EventWriter> open_event_writer() {
    // DZTRADER_HOME 的守卫在 main()（对所有子命令统一），这里只负责打开通道。
    const auto shm_dir = dztrader::paths::shm();
    try {
        auto meta = std::make_shared<dztrader::shm::ChannelMeta>(
            dztrader::shm::ChannelMeta::open_only("dzevent", shm_dir));
        return EventWriter{meta, dztrader::shm::MultiWriter::create(meta, "dz_live_cli")};
    } catch (const std::exception& e) {
        std::fprintf(stderr,
                     "error: event channel unavailable | home=%s shm_dir=%s detail=\"%s\"\n"
                     "hint: the stack must be running (dztraderd creates the event channel)\n",
                     dztrader::paths::home().string().c_str(), shm_dir.string().c_str(), e.what());
        return std::nullopt;
    }
}

int cmd_place(int argc, char** argv) {
    if (argc < 6 || argc > 7) {
        usage();
        return kExitUsage;
    }
    dztrader::ctp::live::OrderInput in;
    in.account_id = argv[2];
    in.instrument_id = argv[3];
    in.price = std::atof(argv[4]);
    in.volume = std::atoi(argv[5]);
    if (argc == 7) {
        const std::string side(argv[6]);
        if (side != "long" && side != "short") {
            std::fprintf(stderr, "error: side must be long or short, got \"%s\"\n", argv[6]);
            return kExitUsage;
        }
        in.short_side = (side == "short");
    }
    if (in.price <= 0.0 || in.volume <= 0) {
        std::fprintf(stderr, "error: price and volume must be positive\n");
        return kExitUsage;
    }

    auto ew = open_event_writer();
    if (!ew.has_value()) {
        return kExitNoChannel;
    }
    // order_id 必须来自全平台共享计数器（生产同源）；本地自造会与库里既有行撞号。
    auto order_meta = dztrader::shm::OrderIdMeta::open_or_create(dztrader::CHANNEL_NAME_ORDER_ID,
                                                                 dztrader::paths::shm());
    const dztrader::OrderId order_id = order_meta.generate();

    const dztrader::OrderReq req = dztrader::ctp::live::build_order_req(in, order_id);
    if (!ew->writer.write_frame(dztrader::FRAME_TD_ORDER_REQ, req)) {
        std::fprintf(stderr, "error: write order frame failed\n");
        return kExitWriteFailed;
    }
    ew->writer.notify_subscribers();
    std::printf("order_id=%lld instrument=%s price=%.3f volume=%d side=%s\n",
                static_cast<long long>(order_id), req.instrument_id, req.price, req.volume,
                in.short_side ? "short" : "long");
    return 0;
}

int cmd_cancel(int argc, char** argv) {
    if (argc != 4) {
        usage();
        return kExitUsage;
    }
    auto ew = open_event_writer();
    if (!ew.has_value()) {
        return kExitNoChannel;
    }
    const auto order_id = static_cast<dztrader::OrderId>(std::atoll(argv[3]));
    if (order_id < 0) {
        std::fprintf(stderr, "error: order_id must be non-negative\n");
        return kExitUsage;
    }
    const dztrader::OrderCancelReq req = dztrader::ctp::live::build_cancel_req(argv[2], order_id);
    if (!ew->writer.write_frame(dztrader::FRAME_TD_ORDER_CANCEL_REQ, req)) {
        std::fprintf(stderr, "error: write cancel frame failed\n");
        return kExitWriteFailed;
    }
    ew->writer.notify_subscribers();
    std::printf("cancel sent account=%s order_id=%lld\n", req.account_id,
                static_cast<long long>(order_id));
    return 0;
}

/// 严格解析 `YYYY-MM-DD`（恰好 10 字符）并校验真实日历日（含闰年 / 月末）；非法返回 nullopt。
std::optional<dztrader::Date> parse_iso_date(const std::string& text) {
    if (text.size() != 10 || text[4] != '-' || text[7] != '-') {
        return std::nullopt;
    }
    for (int i = 0; i < 10; ++i) {
        if (i == 4 || i == 7) {
            continue;
        }
        const char c = text[static_cast<std::string::size_type>(i)];
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
    }
    const int y =
        (text[0] - '0') * 1000 + (text[1] - '0') * 100 + (text[2] - '0') * 10 + (text[3] - '0');
    const int m = (text[5] - '0') * 10 + (text[6] - '0');
    const int d = (text[8] - '0') * 10 + (text[9] - '0');
    try {
        return dztrader::Date::from_year_month_day(y, m, d);
    } catch (const std::invalid_argument&) {
        return std::nullopt;
    }
}

int cmd_account_ready(int argc, char** argv) {
    if (argc != 5) {
        usage();
        return kExitUsage;
    }
    const std::string account_id(argv[2]);
    const std::string day(argv[3]);
    const std::string gateway_name(argv[4]);
    if (account_id.empty()) {
        std::fprintf(stderr, "error: account_id must not be empty\n");
        usage();
        return kExitUsage;
    }
    if (gateway_name.empty()) {
        std::fprintf(stderr, "error: gateway_name must not be empty\n");
        usage();
        return kExitUsage;
    }
    const auto date = parse_iso_date(day);
    if (!date.has_value()) {
        std::fprintf(stderr,
                     "error: date must be YYYY-MM-DD and a valid calendar day, got \"%s\"\n",
                     day.c_str());
        usage();
        return kExitUsage;
    }
    auto ew = open_event_writer();
    if (!ew.has_value()) {
        return kExitNoChannel;
    }
    const dztrader::AccountStatus status = dztrader::ctp::live::build_account_ready(
        account_id, static_cast<dztrader::Date>(*date), gateway_name);
    if (!ew->writer.write_frame(dztrader::FRAME_ACCOUNT_STATUS, status)) {
        std::fprintf(stderr, "error: write account-ready frame failed\n");
        return kExitWriteFailed;
    }
    ew->writer.notify_subscribers();
    std::printf("account_ready account=%s date=%s epoch=%d gateway=%s\n", status.account_id,
                day.c_str(), status.date.days_since_epoch(), status.gateway_name);
    return 0;
}

// ---------------------------------------------------------------------------
// quote: 用 CTP 行情 API 取一个合约的最新价/涨跌停。
// 存在的理由: 选一个「不会立刻成交」的限价需要当前价与涨跌停；凭据不进仓库，
// 由调用方以参数/环境变量给出（与生产配置解耦，也避免把柜台口令写进验证脚本）。
// ---------------------------------------------------------------------------

class QuoteSpi : public CThostFtdcMdSpi {
public:
    explicit QuoteSpi(std::string instrument)
        : instrument_(std::move(instrument)) {}

    void OnFrontConnected() override {
        CThostFtdcReqUserLoginField req{};
        std::snprintf(req.BrokerID, sizeof(req.BrokerID), "%s", broker_.c_str());
        std::snprintf(req.UserID, sizeof(req.UserID), "%s", user_.c_str());
        std::snprintf(req.Password, sizeof(req.Password), "%s", password_.c_str());
        if (api_->ReqUserLogin(&req, 1) != 0) {
            std::fprintf(stderr, "error: ReqUserLogin failed\n");
        }
    }

    void OnRspUserLogin(CThostFtdcRspUserLoginField*,
                        CThostFtdcRspInfoField* info,
                        int,
                        bool) override {
        if (info != nullptr && info->ErrorID != 0) {
            std::fprintf(stderr, "error: md login rejected | error_id=%d msg=\"%s\"\n",
                         info->ErrorID, info->ErrorMsg);
            return;
        }
        char* instruments[1] = {instrument_.data()};
        if (api_->SubscribeMarketData(instruments, 1) != 0) {
            std::fprintf(stderr, "error: SubscribeMarketData failed\n");
        }
    }

    void OnRtnDepthMarketData(CThostFtdcDepthMarketDataField* d) override {
        if (d == nullptr || got_) {
            return;
        }
        last_price_ = d->LastPrice;
        upper_ = d->UpperLimitPrice;
        lower_ = d->LowerLimitPrice;
        update_time_ = d->UpdateTime;
        got_ = true;
    }

    std::string instrument_;
    std::string user_;
    std::string password_;
    std::string broker_;
    CThostFtdcMdApi* api_ = nullptr;
    bool got_ = false;
    double last_price_ = 0.0;
    double upper_ = 0.0;
    double lower_ = 0.0;
    std::string update_time_;
};

int cmd_quote(int argc, char** argv) {
    if (argc < 3) {
        usage();
        return kExitUsage;
    }
    const std::string instrument(argv[2]);
    std::string user = env_or_empty("DZ_MD_USER");
    std::string password = env_or_empty("DZ_MD_PASSWORD");
    std::string broker = env_or_empty("DZ_MD_BROKER");
    std::string front = env_or_empty("DZ_MD_FRONT");
    for (int i = 3; i + 1 < argc; i += 2) {
        const std::string flag(argv[i]);
        const std::string value(argv[i + 1]);
        if (flag == "--md-user") {
            user = value;
        } else if (flag == "--md-password") {
            password = value;
        } else if (flag == "--md-broker") {
            broker = value;
        } else if (flag == "--md-front") {
            front = value;
        } else {
            std::fprintf(stderr, "error: unknown option %s\n", flag.c_str());
            return kExitUsage;
        }
    }
    if (user.empty() || password.empty() || front.empty()) {
        std::fprintf(stderr,
                     "error: quote needs --md-user / --md-password / --md-front "
                     "(or DZ_MD_USER / DZ_MD_PASSWORD / DZ_MD_FRONT)\n");
        return kExitUsage;
    }
    if (broker.empty()) {
        broker = "9999";
    }

    QuoteSpi spi(instrument);
    spi.user_ = user;
    spi.password_ = password;
    spi.broker_ = broker;
    // flow 目录必须预先存在（CTP 原文要求），放 .cache 下避免污染仓库。
    const auto flow_dir = dztrader::paths::cache() / "dz_live_cli_md_flow";
    std::error_code ec;
    std::filesystem::create_directories(flow_dir, ec);
    auto* api = CThostFtdcMdApi::CreateFtdcMdApi((flow_dir.string() + "/").c_str(), false, false);
    if (api == nullptr) {
        std::fprintf(stderr, "error: CreateFtdcMdApi failed\n");
        return kExitQuoteTimeout;
    }
    spi.api_ = api;
    api->RegisterSpi(&spi);
    api->RegisterFront(front.data());
    api->Init();
    for (int i = 0; i < 200 && !spi.got_; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    api->Release();
    if (!spi.got_) {
        std::fprintf(stderr, "error: no quote within 20s | instrument=%s front=%s\n",
                     instrument.c_str(), front.c_str());
        return kExitQuoteTimeout;
    }
    std::printf("quote instrument=%s last=%.3f upper=%.3f lower=%.3f time=%s\n", instrument.c_str(),
                spi.last_price_, spi.upper_, spi.lower_, spi.update_time_.c_str());
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        usage();
        return kExitUsage;
    }
    // AGENTS §一.2 硬门禁: 任何 dz* 可执行文件都不得在未设 DZTRADER_HOME 时运行——
    // paths::*() 会在真实 home 下建 shm/ db/ cache/，难以清理。所有子命令统一在此守卫
    // （quote 也用到 paths::cache()，此前只守了 place/cancel，是个真实缺口）。
    if (env_or_empty("DZTRADER_HOME").empty()) {
        std::fprintf(stderr,
                     "error: DZTRADER_HOME is not set | advice=\"point it at the project "
                     ".cache/verify_home or .dztrader_dev\"\n");
        return kExitNoChannel;
    }
    const std::string cmd(argv[1]);
    if (cmd == "-h" || cmd == "--help") {
        usage();
        return 0;
    }
    if (cmd == "place") {
        return cmd_place(argc, argv);
    }
    if (cmd == "cancel") {
        return cmd_cancel(argc, argv);
    }
    if (cmd == "account-ready") {
        return cmd_account_ready(argc, argv);
    }
    if (cmd == "quote") {
        return cmd_quote(argc, argv);
    }
    usage();
    return kExitUsage;
}
