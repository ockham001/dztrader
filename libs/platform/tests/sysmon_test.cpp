#include <gtest/gtest.h>

#include <dztrader/platform/frame_codec.h>
#include <dztrader/platform/sysmon.h>
#include <dztrader/shm/channel_meta.h>
#include <dztrader/shm/frame_view.h>
#include <dztrader/shm/reader.h>
#include <dztrader/shm/writer.h>
#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace dztrader::platform {
namespace {

using dztrader::shm::ChannelConfig;
using dztrader::shm::ChannelMeta;
using dztrader::shm::FrameView;
using dztrader::shm::MultiWriter;
using dztrader::shm::Reader;

constexpr uint64_t kMB = 1024 * 1024;

/// 构造契约合法的最小快照（系统信息 + CPU 总使用率，其余域 null）。
SysmonSnapshot make_snapshot() {
    SysmonSnapshot snap;
    snap.source = "dzsysmon";
    snap.timestamp = 1790000005000;
    snap.sampling.measure_interval_ms = 1000;
    snap.sampling.last_sample_unix_ms = 1790000005123;
    snap.sampling.missed_ticks = 2;
    snap.platform = {.family = "linux",
                     .version = "Ubuntu 24.04.1 LTS",
                     .kernel = "6.8.0-45-generic",
                     .arch = "x86_64",
                     .build = 0};
    snap.system = {.hostname = "trade-01",
                   .cpu_model = "AMD Ryzen 9 7950X 16-Core Processor",
                   .logical_cores = 32,
                   .boot_time_unix_sec = 1789990000,
                   .uptime_sec = 10005};
    snap.cpu.total.usage_ratio = 0.187;
    snap.memory = std::nullopt;
    snap.swap = std::nullopt;
    snap.volumes = std::nullopt;
    snap.disk_io = std::nullopt;
    snap.network = std::nullopt;
    snap.shm_dir = std::nullopt;
    // 时钟偏差域：#295 起快照恒携带域内空态（「尚未探测」），不是 null——null 只表示
    // 该域被配置关闭（契约 sysmon §2.9）。
    snap.clock = SysmonClockInfo{};
    snap.availability.platform_description = "Ubuntu 24.04.1 LTS (kernel 6.8.0-45-generic)";
    for (const char* key :
         {"system", "cpu.total", "cpu.cores", "cpu.load_average", "cpu.context_switches",
          "cpu.frequency", "memory", "swap", "volumes", "disk_io", "network", "shm_dir",
          "temperature", "clock.offset", "clock.sync_service"}) {
        snap.availability.metrics[key] = {.available = false,
                                          .reason = std::string("not_implemented")};
    }
    snap.availability.metrics["system"].available = true;
    snap.availability.metrics["system"].reason = std::nullopt;
    snap.availability.metrics["cpu.total"].available = true;
    snap.availability.metrics["cpu.total"].reason = std::nullopt;
    // 空态下偏差「测不到」按契约 §2.5 是 no_reference（不是 not_implemented）。
    snap.availability.metrics["clock.offset"].reason = std::string("no_reference");
    return snap;
}

class SysmonFrameTest : public ::testing::Test {
protected:
    std::string channel_name_;
    std::filesystem::path shm_dir_;
    std::shared_ptr<ChannelMeta> meta_;
    std::optional<MultiWriter> writer_;
    std::optional<Reader> reader_;

    void SetUp() override {
        channel_name_ = "dz_test_sysmon_" + std::to_string(reinterpret_cast<uintptr_t>(this));
        shm_dir_ = std::filesystem::temp_directory_path() / channel_name_;
        std::filesystem::remove_all(shm_dir_);
        const ChannelConfig cfg{
            .channel_name = channel_name_,
            .shm_dir = shm_dir_,
            .meta_file_size = 4 * kMB,
            .page_size = 1 * kMB,
            .lock_memory = false,
            .prefetch_memory = false,
        };
        meta_ = std::make_shared<ChannelMeta>(ChannelMeta::open_or_create(cfg));
        writer_ = MultiWriter::create(meta_, "test_writer");
        reader_ = Reader::create(meta_, channel_name_ + ".test_reader");
    }

    void TearDown() override {
        reader_.reset();
        writer_.reset();
        meta_.reset();
        std::error_code ec;
        std::filesystem::remove_all(shm_dir_, ec);
    }
};

// 网卡信息的 C++ 字段名避开 Windows `interface` 宏，但 JSON 键必须是契约的 `interface`。
TEST(SysmonSnapshotJsonTest, NetworkInfoSerializationKeepsContractKeys) {
    SysmonNetworkInfo network;
    network.interface_name = "eth0";
    network.rx_bytes_total = 100;
    network.tx_bytes_total = 200;
    network.rx_bytes_per_sec = 1.5;
    network.is_virtual = true;

    const nlohmann::json j = network;
    EXPECT_EQ(j["interface"], "eth0");
    EXPECT_FALSE(j.contains("interface_name"));
    EXPECT_EQ(j["rx_bytes_total"], 100);
    EXPECT_DOUBLE_EQ(j["rx_bytes_per_sec"].get<double>(), 1.5);
    EXPECT_TRUE(j["is_virtual"].get<bool>());

    const auto decoded = j.get<SysmonNetworkInfo>();
    EXPECT_EQ(decoded.interface_name, "eth0");
    EXPECT_EQ(decoded.tx_bytes_total, 200u);
    ASSERT_TRUE(decoded.rx_bytes_per_sec.has_value());
    EXPECT_DOUBLE_EQ(*decoded.rx_bytes_per_sec, 1.5);
    EXPECT_TRUE(decoded.is_virtual);
}

// 契约 sysmon §7：八个 `*_total` 是累计计数器，没有"不可用"语义——缺失即校验失败
// （不得像速率那样允许 null/缺省）。
namespace {

/// 一份形状合法的 network[] 条目（八个累计计数器 + 六个可空速率 + is_virtual）。
nlohmann::json valid_network_entry() {
    return {{"interface", "eth0"},          {"rx_bytes_total", 1},
            {"tx_bytes_total", 2},          {"rx_packets_total", 3},
            {"tx_packets_total", 4},        {"rx_errors_total", 0},
            {"tx_errors_total", 0},         {"rx_drops_total", 5},
            {"tx_drops_total", 6},          {"rx_bytes_per_sec", 0.5},
            {"tx_bytes_per_sec", nullptr},  {"rx_errors_per_sec", nullptr},
            {"tx_errors_per_sec", nullptr}, {"rx_drops_per_sec", nullptr},
            {"tx_drops_per_sec", nullptr},  {"is_virtual", false}};
}

}  // namespace

// 含网卡条目的快照应通过契约校验（network[] 的 `interface` 键与 per-entry 规则）。
TEST(SysmonSnapshotValidateTest, AcceptsNetworkEntries) {
    auto snap = make_snapshot();
    auto j = nlohmann::json(snap);
    j["network"] = nlohmann::json::array({valid_network_entry()});
    j["availability"]["metrics"]["network"] = {{"available", true}};
    EXPECT_EQ(SysmonSnapshot::validate(j), std::nullopt);
}

TEST(SysmonSnapshotValidateTest, RejectsNetworkEntryMissingCumulativeCounter) {
    auto snap = make_snapshot();
    auto j = nlohmann::json(snap);
    j["availability"]["metrics"]["network"] = {{"available", true}};
    for (const char* key :
         {"rx_bytes_total", "tx_bytes_total", "rx_packets_total", "tx_packets_total",
          "rx_errors_total", "tx_errors_total", "rx_drops_total", "tx_drops_total"}) {
        auto missing = valid_network_entry();
        missing.erase(key);
        j["network"] = nlohmann::json::array({missing});
        EXPECT_NE(SysmonSnapshot::validate(j), std::nullopt) << "missing " << key;
    }
    // 累计计数器也不接受显式 null（与速率字段的 null 语义不同）。
    auto nulled = valid_network_entry();
    nulled["rx_bytes_total"] = nullptr;
    j["network"] = nlohmann::json::array({nulled});
    EXPECT_NE(SysmonSnapshot::validate(j), std::nullopt);
}

TEST(SysmonSnapshotValidateTest, RejectsDuplicateInterfaceAndMissingVirtualFlag) {
    auto snap = make_snapshot();
    auto j = nlohmann::json(snap);
    j["availability"]["metrics"]["network"] = {{"available", true}};

    // interface 帧内唯一（契约 sysmon §7）
    const auto entry = valid_network_entry();
    j["network"] = nlohmann::json::array({entry, entry});
    EXPECT_NE(SysmonSnapshot::validate(j), std::nullopt);

    // is_virtual 必填 bool（不是可选默认值）
    auto no_flag = valid_network_entry();
    no_flag.erase("is_virtual");
    j["network"] = nlohmann::json::array({no_flag});
    EXPECT_NE(SysmonSnapshot::validate(j), std::nullopt);

    // interface 非空
    auto empty_name = valid_network_entry();
    empty_name["interface"] = "";
    j["network"] = nlohmann::json::array({empty_name});
    EXPECT_NE(SysmonSnapshot::validate(j), std::nullopt);
}

// 契约 sysmon §2.3/§2.4：temperature[] 与 cpu.core_frequencies[] 的合法条目通过校验，
// 序列化键名与可空语义保持契约形状。
TEST(SysmonSnapshotValidateTest, AcceptsTemperatureAndCoreFrequencies) {
    auto snap = make_snapshot();
    snap.cpu.core_frequencies = std::vector<SysmonCoreFrequency>{
        SysmonCoreFrequency{.index = 0, .mhz = 3600},
        SysmonCoreFrequency{.index = 2, .mhz = 3800},
    };
    snap.temperature = std::vector<SysmonTemperatureInfo>{
        SysmonTemperatureInfo{
            .sensor = "coretemp#hwmon3:Package id 0",
            .chip = "coretemp",
            .label = "Package id 0",
            .celsius = 45.5,
        },
    };
    snap.availability.metrics["cpu.frequency"] = {.available = true, .reason = std::nullopt};
    snap.availability.metrics["temperature"] = {.available = true, .reason = std::nullopt};

    auto j = nlohmann::json(snap);
    ASSERT_TRUE(j["cpu"]["core_frequencies"].is_array());
    EXPECT_EQ(j["cpu"]["core_frequencies"][0]["index"], 0);
    EXPECT_EQ(j["cpu"]["core_frequencies"][0]["mhz"], 3600);
    ASSERT_TRUE(j["temperature"].is_array());
    EXPECT_EQ(j["temperature"][0]["sensor"], "coretemp#hwmon3:Package id 0");
    // additive 字段（#126）：序列化出 chip 与 label，sensor 取值不变（历史库维度键）。
    EXPECT_EQ(j["temperature"][0]["chip"], "coretemp");
    EXPECT_EQ(j["temperature"][0]["label"], "Package id 0");
    EXPECT_DOUBLE_EQ(j["temperature"][0]["celsius"].get<double>(), 45.5);
    EXPECT_EQ(SysmonSnapshot::validate(j), std::nullopt);

    // null 表示本平台不可用/无传感器，是契约允许的形状（默认快照即 null）。
    j["cpu"]["core_frequencies"] = nullptr;
    j["temperature"] = nullptr;
    EXPECT_EQ(SysmonSnapshot::validate(j), std::nullopt);
}

// 快照 JSON 结构应与契约一致（可选域序列化为 null、availability 不出现 null reason）。
TEST(SysmonSnapshotJsonTest, DefaultSnapshotShape) {
    const auto snap = make_snapshot();
    const nlohmann::json j = snap;
    EXPECT_EQ(j["platform"]["family"], "linux");
    EXPECT_TRUE(j["memory"].is_null());
    EXPECT_TRUE(j["temperature"].is_null());
    EXPECT_TRUE(j["cpu"]["load_average"].is_null());
    EXPECT_TRUE(j["cpu"]["core_frequencies"].is_null());
    EXPECT_TRUE(j["cpu"]["cores"].is_array());
    EXPECT_FALSE(j["availability"]["metrics"]["system"].contains("reason"));
    EXPECT_EQ(j["availability"]["metrics"]["memory"]["reason"], "not_implemented");
    EXPECT_EQ(SysmonSnapshot::validate(j), std::nullopt);
}

// 契约 sysmon §7：发送方不得输出 `alerts`；消费方无需校验其缺席——旧版本发送方仍携带时
// 按未知字段忽略，新旧版本短暂并存不报错。
TEST(SysmonSnapshotValidateTest, IgnoresUnknownLegacyAlertsField) {
    auto j = nlohmann::json(make_snapshot());
    ASSERT_FALSE(j.contains("alerts"));
    // 旧发送方的空数组是未知字段，不参与校验。
    j["alerts"] = nlohmann::json::array();
    EXPECT_EQ(SysmonSnapshot::validate(j), std::nullopt);
    // 旧发送方携带真实条目时同样按未知字段忽略（其形状不再有任何校验语义）。
    j["alerts"].push_back({{"kind", "memory_used"}, {"subject", ""}, {"since", 17}});
    j["alerts"].push_back({{"kind", "volume_free"}, {"subject", "/data"}, {"since", 23}});
    EXPECT_EQ(SysmonSnapshot::validate(j), std::nullopt);
    // 即便旧字段形状损坏也不影响快照校验（消费方只校验契约内字段）。
    j["alerts"] = nlohmann::json::object();
    EXPECT_EQ(SysmonSnapshot::validate(j), std::nullopt);
}

// 契约 sysmon §2.4（#74）：内存 cached_bytes / buffers_bytes 允许 null（本平台不提供/
// 本帧未读到）或非负整数且不超过 total_bytes。
TEST(SysmonSnapshotValidateTest, AcceptsMemoryWithCacheFields) {
    auto snap = make_snapshot();
    snap.memory = SysmonMemoryInfo{.total_bytes = 1024,
                                   .available_bytes = 512,
                                   .used_bytes = 512,
                                   .used_ratio = 0.5,
                                   .cached_bytes = 256,
                                   .buffers_bytes = 64};
    snap.availability.metrics["memory"].available = true;
    snap.availability.metrics["memory"].reason = std::nullopt;
    const auto j = nlohmann::json(snap);
    EXPECT_EQ(SysmonSnapshot::validate(j), std::nullopt);

    // Windows：buffers 不提供（null），cached 仍可得。
    auto windows_like = j;
    windows_like["memory"]["buffers_bytes"] = nullptr;
    EXPECT_EQ(SysmonSnapshot::validate(windows_like), std::nullopt);

    // 两者都可为 null（平台不提供）。
    auto no_cache = j;
    no_cache["memory"]["cached_bytes"] = nullptr;
    no_cache["memory"]["buffers_bytes"] = nullptr;
    EXPECT_EQ(SysmonSnapshot::validate(no_cache), std::nullopt);
}

// ===== 契约 sysmon §2.9 / §7：clock 域 =====

namespace {

/// 契约 §2.9「尚未探测」空态：对象存在、测量字段全 null、`last_probe_unix_ms = 0`。
nlohmann::json clock_empty_state() {
    return {{"offset_ms", nullptr},
            {"bound_ms", nullptr},
            {"source", ""},
            {"source_stratum", nullptr},
            {"last_probe_unix_ms", 0},
            {"servers", nlohmann::json::array()},
            {"daemons", nlohmann::json::array()},
            {"daemon_conflict", false},
            {"kernel_synced", nullptr}};
}

/// 契约 §2.9「部分失败」：聚合值来自成功台，`servers` 保留失败明细与原因。
nlohmann::json clock_probed_state() {
    auto clock = clock_empty_state();
    clock["offset_ms"] = 12.4;
    clock["bound_ms"] = 48.7;
    clock["source"] = "ntp.aliyun.com";
    clock["source_stratum"] = 2;
    clock["last_probe_unix_ms"] = 1'790'000'004'000;
    clock["servers"] = nlohmann::json::array({{{"host", "ntp.aliyun.com"},
                                               {"ok", true},
                                               {"offset_ms", 12.4},
                                               {"bound_ms", 48.7},
                                               {"rtt_ms", 60.0},
                                               {"stratum", 2},
                                               {"error", nullptr}},
                                              {{"host", "cn.pool.ntp.org"},
                                               {"ok", false},
                                               {"offset_ms", nullptr},
                                               {"bound_ms", nullptr},
                                               {"rtt_ms", nullptr},
                                               {"stratum", nullptr},
                                               {"error", "timeout"}}});
    clock["daemons"] = nlohmann::json::array({{{"name", "chronyd"}, {"running", true}}});
    clock["kernel_synced"] = true;
    return clock;
}

/// 默认快照 + 指定 clock 域；两个新可用性键同时补齐（键集合属 §2.5，与域形状独立）。
///
/// `clock = null` 表示「该域被配置关闭」，按 §3.1.1 两键应为 `disabled_by_config`；
/// 非 null 且带聚合偏差时偏差键可用，否则沿用骨架期空态的 `no_reference`。
/// 服务枚举能力自 #298 落地起在两平台基线内恒可用（`daemons` 为空只是事实），
/// 因此非关闭态下为 `available=true`（契约 §2.5）。
/// 校验层**刻意不校验**可用性键与域之间的对应关系（校验器看不到配置，那是发送方义务）。
nlohmann::json make_snapshot_with_clock(nlohmann::json clock) {
    auto j = nlohmann::json(make_snapshot());
    const bool disabled = clock.is_null();
    // 非法形状（非对象）也要能走到校验器：只在对象上取字段，避免 operator[] 抛异常。
    const bool has_offset = !disabled && clock.is_object() && clock.contains("offset_ms") &&
                            !clock["offset_ms"].is_null();
    j["clock"] = std::move(clock);
    j["availability"]["metrics"]["clock.offset"] =
        disabled ? nlohmann::json{{"available", false}, {"reason", "disabled_by_config"}}
                 : (has_offset ? nlohmann::json{{"available", true}}
                               : nlohmann::json{{"available", false}, {"reason", "no_reference"}});
    j["availability"]["metrics"]["clock.sync_service"] =
        disabled ? nlohmann::json{{"available", false}, {"reason", "disabled_by_config"}}
                 : nlohmann::json{{"available", true}};
    return j;
}

/// 断言 clock 域形状被拒绝，且错误消息可定位到 clock（英文、小写开头、无句号）。
void expect_clock_rejected(const nlohmann::json& clock, std::string_view why) {
    const auto error = SysmonSnapshot::validate(make_snapshot_with_clock(clock));
    ASSERT_TRUE(error.has_value()) << "expected rejection: " << why;
    EXPECT_NE(error->find("clock"), std::string::npos)
        << "error must point at the clock domain, got: " << *error << " (" << why << ")";
}

}  // namespace

// 契约 §2.9：空态（尚未探测）与正常态（部分失败）都必须通过校验；online null 语义
// 只表示「该域被配置关闭」，形状仍由调用方负责。
TEST(SysmonSnapshotValidateTest, AcceptsClockEmptyAndProbedStates) {
    EXPECT_EQ(SysmonSnapshot::validate(make_snapshot_with_clock(clock_empty_state())),
              std::nullopt);
    EXPECT_EQ(SysmonSnapshot::validate(make_snapshot_with_clock(clock_probed_state())),
              std::nullopt);

    // 全部失败空态：last_probe 已前进、聚合值仍为 null、明细带失败原因（§2.9）。
    auto all_failed = clock_empty_state();
    all_failed["last_probe_unix_ms"] = 1'790'000'003'000;
    all_failed["servers"] = nlohmann::json::array({{{"host", "ntp.aliyun.com"},
                                                    {"ok", false},
                                                    {"offset_ms", nullptr},
                                                    {"bound_ms", nullptr},
                                                    {"rtt_ms", nullptr},
                                                    {"stratum", nullptr},
                                                    {"error", "timeout"}}});
    EXPECT_EQ(SysmonSnapshot::validate(make_snapshot_with_clock(all_failed)), std::nullopt);

    // 五种失败原因都是合法取值（§2.9 servers[].error）。取值来自类型层单一真相源
    // （`SYSMON_CLOCK_ERROR_CODES`），这里直接遍历它——校验器与发送方共用同一份，
    // 改动取值时两侧不会各自漂移（review-checklist §2.4）。
    for (const char* code : platform::SYSMON_CLOCK_ERROR_CODES) {
        auto state = clock_empty_state();
        auto entry = nlohmann::json{{"host", "ntp.aliyun.com"},
                                    {"ok", false},
                                    {"offset_ms", nullptr},
                                    {"bound_ms", nullptr},
                                    {"rtt_ms", nullptr},
                                    {"stratum", nullptr},
                                    {"error", code}};
        state["last_probe_unix_ms"] = 1;
        state["servers"] = nlohmann::json::array({entry});
        EXPECT_EQ(SysmonSnapshot::validate(make_snapshot_with_clock(state)), std::nullopt) << code;
    }

    // 域为 null 是「配置关闭」的表达（§2.9），形状校验接受。
    EXPECT_EQ(SysmonSnapshot::validate(make_snapshot_with_clock(nullptr)), std::nullopt);
}

// 契约 §7：`offset_ms` / `bound_ms` / `source_stratum` 同生共死；`source` 空串当且仅当
// 三者全 null；取值范围与非可空字段的 null 一律拒绝。
TEST(SysmonSnapshotValidateTest, RejectsClockAggregateViolations) {
    {  // 键必须存在（null 允许，键必须在——与其它可选域同口径）
        auto j = make_snapshot_with_clock(clock_empty_state());
        j.erase("clock");
        const auto error = SysmonSnapshot::validate(j);
        ASSERT_TRUE(error.has_value());
        EXPECT_NE(error->find("clock"), std::string::npos);
    }
    {  // 非 null 时必须为对象
        expect_clock_rejected(42, "clock must be an object");
        expect_clock_rejected(nlohmann::json::array(), "clock must be an object");
    }
    {  // 同生共死：有偏差就必有界（AC 明确的反例）
        auto offset_only = clock_empty_state();
        offset_only["offset_ms"] = 12.4;
        expect_clock_rejected(offset_only, "offset_ms without bound_ms");

        auto bound_only = clock_empty_state();
        bound_only["bound_ms"] = 48.7;
        expect_clock_rejected(bound_only, "bound_ms without offset_ms");

        auto stratum_only = clock_empty_state();
        stratum_only["source_stratum"] = 2;
        expect_clock_rejected(stratum_only, "source_stratum without offset_ms");
    }
    {  // source 与三个测量字段同生共死
        auto empty_source_with_offset = clock_probed_state();
        empty_source_with_offset["source"] = "";
        expect_clock_rejected(empty_source_with_offset, "empty source with measurements");

        auto non_empty_source_without = clock_empty_state();
        non_empty_source_without["source"] = "ntp.aliyun.com";
        expect_clock_rejected(non_empty_source_without, "source without measurements");
    }
    {  // 取值范围与类型
        auto negative_bound = clock_probed_state();
        negative_bound["bound_ms"] = -1.0;
        expect_clock_rejected(negative_bound, "negative bound_ms");

        for (const auto& stratum :
             {nlohmann::json(0), nlohmann::json(16), nlohmann::json(2.5), nlohmann::json("2")}) {
            auto bad_stratum = clock_probed_state();
            bad_stratum["source_stratum"] = stratum;
            expect_clock_rejected(bad_stratum, "source_stratum out of [1,15] or non-integer");
        }

        auto negative_probe = clock_empty_state();
        negative_probe["last_probe_unix_ms"] = -1;
        expect_clock_rejected(negative_probe, "negative last_probe_unix_ms");

        auto missing_probe = clock_empty_state();
        missing_probe.erase("last_probe_unix_ms");
        expect_clock_rejected(missing_probe, "missing last_probe_unix_ms");

        auto null_source = clock_probed_state();
        null_source["source"] = nullptr;
        expect_clock_rejected(null_source, "source must be a string (null not allowed)");

        auto bad_conflict = clock_empty_state();
        bad_conflict["daemon_conflict"] = "no";
        expect_clock_rejected(bad_conflict, "daemon_conflict must be a bool");

        auto missing_conflict = clock_empty_state();
        missing_conflict.erase("daemon_conflict");
        expect_clock_rejected(missing_conflict, "missing daemon_conflict");

        auto bad_kernel_synced = clock_empty_state();
        bad_kernel_synced["kernel_synced"] = 1;
        expect_clock_rejected(bad_kernel_synced, "kernel_synced must be bool or null");

        auto null_servers = clock_empty_state();
        null_servers["servers"] = nullptr;
        expect_clock_rejected(null_servers, "servers must be an array (null not allowed)");

        auto null_daemons = clock_empty_state();
        null_daemons["daemons"] = nullptr;
        expect_clock_rejected(null_daemons, "daemons must be an array (null not allowed)");
    }
}

// 契约 §7 的合法边界（闭区间端点与 0）：0 偏差 / 0 误差界 / 0 时延、stratum 1 与 15、
// 负偏差（本地慢）都必须被接受——否则把 `>= 0` 收紧成 `> 0`、`[1,15]` 收紧成 `[2,14]`
// 也测不出来（反例已由 RejectsClock* 覆盖）。
TEST(SysmonSnapshotValidateTest, AcceptsClockBoundaryValues) {
    auto zero = clock_probed_state();
    zero["offset_ms"] = 0.0;
    zero["bound_ms"] = 0.0;
    zero["source_stratum"] = 1;
    zero["servers"][0]["offset_ms"] = 0.0;
    zero["servers"][0]["bound_ms"] = 0.0;
    zero["servers"][0]["rtt_ms"] = 0.0;
    zero["servers"][0]["stratum"] = 1;
    EXPECT_EQ(SysmonSnapshot::validate(make_snapshot_with_clock(zero)), std::nullopt);

    auto negative_offset = clock_probed_state();
    negative_offset["offset_ms"] = -12.4;  // 正 = 本地快；负值（本地慢）同样合法
    negative_offset["source_stratum"] = 15;
    negative_offset["servers"][0]["offset_ms"] = -12.4;
    negative_offset["servers"][0]["stratum"] = 15;
    EXPECT_EQ(SysmonSnapshot::validate(make_snapshot_with_clock(negative_offset)), std::nullopt);
}

// 契约 §7：`servers[]` 的 `ok` 二态决定其余字段可空性——`ok=true` 必须四项测量齐全且
// `error=null`；`ok=false` 必须给出五种失败原因之一且四项测量全为 null。
TEST(SysmonSnapshotValidateTest, RejectsClockServerViolations) {
    const auto base = clock_probed_state();

    {  // host 非空且帧内唯一
        auto duplicate = base;
        duplicate["servers"][1]["host"] = "ntp.aliyun.com";
        expect_clock_rejected(duplicate, "duplicate host");

        auto empty_host = base;
        empty_host["servers"][0]["host"] = "";
        expect_clock_rejected(empty_host, "empty host");

        auto missing_host = base;
        missing_host["servers"][0].erase("host");
        expect_clock_rejected(missing_host, "missing host");
    }
    {  // ok 必填 bool
        auto missing_ok = base;
        missing_ok["servers"][0].erase("ok");
        expect_clock_rejected(missing_ok, "missing ok");

        auto non_bool_ok = base;
        non_bool_ok["servers"][0]["ok"] = "true";
        expect_clock_rejected(non_bool_ok, "ok must be a bool");

        auto non_object = base;
        non_object["servers"][0] = 1;
        expect_clock_rejected(non_object, "server entry must be an object");
    }
    {  // ok=true：error 必须为 null，四项测量必须非 null
        auto with_error = base;
        with_error["servers"][0]["error"] = "timeout";
        expect_clock_rejected(with_error, "ok=true must not carry an error");

        auto missing_error = base;
        missing_error["servers"][0].erase("error");
        expect_clock_rejected(missing_error, "ok=true must carry error=null");

        for (const char* key : {"offset_ms", "bound_ms", "rtt_ms", "stratum"}) {
            auto nulled = base;
            nulled["servers"][0][key] = nullptr;
            expect_clock_rejected(nulled, std::string("ok=true with null ") + key);
        }

        auto negative_rtt = base;
        negative_rtt["servers"][0]["rtt_ms"] = -1.0;
        expect_clock_rejected(negative_rtt, "negative rtt_ms");

        for (const auto& stratum : {nlohmann::json(0), nlohmann::json(16)}) {
            auto bad_stratum = base;
            bad_stratum["servers"][0]["stratum"] = stratum;
            expect_clock_rejected(bad_stratum, "server stratum out of [1,15]");
        }

        auto non_numeric_offset = base;
        non_numeric_offset["servers"][0]["offset_ms"] = "12.4";
        expect_clock_rejected(non_numeric_offset, "offset_ms must be a number or null");
    }
    {  // ok=false：error 必须非空且取五种原因之一，四项测量必须为 null
        auto null_error = base;
        null_error["servers"][1]["error"] = nullptr;
        expect_clock_rejected(null_error, "ok=false must carry an error");

        auto empty_error = base;
        empty_error["servers"][1]["error"] = "";
        expect_clock_rejected(empty_error, "ok=false error must be non-empty");

        auto unknown_error = base;
        unknown_error["servers"][1]["error"] = "unknown_code";
        expect_clock_rejected(unknown_error, "ok=false error must be a known reason");

        for (const auto& [key, value] :
             std::initializer_list<std::pair<const char*, nlohmann::json>>{
                 {"offset_ms", 1.0}, {"bound_ms", 1.0}, {"rtt_ms", 1.0}, {"stratum", 2}}) {
            auto filled = base;
            filled["servers"][1][key] = value;
            expect_clock_rejected(filled, std::string("ok=false with ") + key);
        }
    }
}

// 契约 §7：`daemons[]` 的 `name` 非空且唯一、`running` 为 bool；
// `daemon_conflict` 必须等于「running=true 的不同服务数 ≥ 2」。
TEST(SysmonSnapshotValidateTest, RejectsClockDaemonViolations) {
    const auto base = clock_probed_state();

    {  // name 非空且帧内唯一
        auto duplicate = base;
        duplicate["daemons"] = nlohmann::json::array(
            {{{"name", "chronyd"}, {"running", true}}, {{"name", "chronyd"}, {"running", false}}});
        expect_clock_rejected(duplicate, "duplicate daemon name");

        auto empty_name = base;
        empty_name["daemons"][0]["name"] = "";
        expect_clock_rejected(empty_name, "empty daemon name");

        auto non_object = base;
        non_object["daemons"][0] = "chronyd";
        expect_clock_rejected(non_object, "daemon entry must be an object");
    }
    {  // running 必须为 bool
        auto missing_running = base;
        missing_running["daemons"][0].erase("running");
        expect_clock_rejected(missing_running, "missing running");

        auto non_bool_running = base;
        non_bool_running["daemons"][0]["running"] = 1;
        expect_clock_rejected(non_bool_running, "running must be a bool");
    }
    {  // daemon_conflict 与运行服务数一致（≥2 种）
        auto two_running_no_flag = base;
        two_running_no_flag["daemons"] = nlohmann::json::array(
            {{{"name", "chronyd"}, {"running", true}}, {{"name", "ntpd"}, {"running", true}}});
        expect_clock_rejected(two_running_no_flag,
                              "two running daemons with daemon_conflict=false");

        auto one_running_with_flag = base;
        one_running_with_flag["daemon_conflict"] = true;
        expect_clock_rejected(one_running_with_flag,
                              "daemon_conflict=true with one running daemon");

        auto empty_with_flag = clock_empty_state();
        empty_with_flag["daemon_conflict"] = true;
        expect_clock_rejected(empty_with_flag, "daemon_conflict=true with no daemons");

        // 两台不同服务运行 + flag=true → 合法；一台运行一台停止 + flag=false 也合法。
        auto conflict = base;
        conflict["daemons"] = nlohmann::json::array(
            {{{"name", "chronyd"}, {"running", true}}, {{"name", "ntpd"}, {"running", true}}});
        conflict["daemon_conflict"] = true;
        EXPECT_EQ(SysmonSnapshot::validate(make_snapshot_with_clock(conflict)), std::nullopt);

        auto mixed = base;
        mixed["daemons"] = nlohmann::json::array(
            {{{"name", "chronyd"}, {"running", true}}, {{"name", "ntpd"}, {"running", false}}});
        EXPECT_EQ(SysmonSnapshot::validate(make_snapshot_with_clock(mixed)), std::nullopt);
    }
}

// 帧编解码：写入无 instance_id 快照帧 → 读出 → 解析 → 校验通过。
TEST_F(SysmonFrameTest, SnapshotFrameRoundTrip) {
    const auto snap = make_snapshot();
    ASSERT_TRUE(write_ext_json(*writer_, dztrader::FRAME_RTN_SYSMON_SNAPSHOT, snap));

    const auto* raw = reader_->next_frame();
    ASSERT_NE(raw, nullptr);
    const FrameView view(raw);
    EXPECT_EQ(view.type(), dztrader::FRAME_RTN_SYSMON_SNAPSHOT);
    const auto payload = nlohmann::json::parse(
        reinterpret_cast<const char*>(view.ext_payload()),
        reinterpret_cast<const char*>(view.ext_payload()) + view.ext_payload_size());
    EXPECT_EQ(payload, nlohmann::json(snap));
    EXPECT_EQ(SysmonSnapshot::validate(payload), std::nullopt);
}

// 配置帧编解码：带 instance_id 定向帧 → instance_id/payload 均正确，配置校验通过。
TEST_F(SysmonFrameTest, ConfigFrameRoundTrip) {
    const auto cfg = SysmonConfig::default_config();
    const auto payload = nlohmann::json(cfg);
    ASSERT_TRUE(
        write_ext_inst_json_obj(*writer_, dztrader::FRAME_RTN_SYSMON_CONFIG, "dzsysmon", payload));

    const auto* raw = reader_->next_frame();
    ASSERT_NE(raw, nullptr);
    const FrameView view(raw);
    EXPECT_EQ(view.type(), dztrader::FRAME_RTN_SYSMON_CONFIG);
    EXPECT_EQ(std::string(view.ext_inst_id()), "dzsysmon");
    const auto decoded = nlohmann::json::parse(
        reinterpret_cast<const char*>(view.ext_inst_payload()),
        reinterpret_cast<const char*>(view.ext_inst_payload()) + view.ext_inst_payload_size());
    EXPECT_EQ(decoded, payload);
    EXPECT_EQ(SysmonConfig::validate(decoded), std::nullopt);
}

// 校验：比率越界、内存口径不一致、不可用缺 reason、显式 null 非允许位置均拒绝。
TEST(SysmonSnapshotValidateTest, RejectsInvalidPayloads) {
    {  // usage_ratio 越界
        auto snap = make_snapshot();
        auto j = nlohmann::json(snap);
        j["cpu"]["total"]["usage_ratio"] = 1.25;
        EXPECT_TRUE(SysmonSnapshot::validate(j).has_value());
    }
    {  // 内存已用 != 总量 - 可用
        auto snap = make_snapshot();
        auto j = nlohmann::json(snap);
        j["memory"] = {{"total_bytes", 100}, {"available_bytes", 40}, {"used_bytes", 50}};
        EXPECT_TRUE(SysmonSnapshot::validate(j).has_value());
    }
    {  // memory.cached_bytes 超过 total_bytes
        auto snap = make_snapshot();
        auto j = nlohmann::json(snap);
        j["memory"] = {{"total_bytes", 100}, {"available_bytes", 40}, {"used_bytes", 60},
                       {"used_ratio", 0.6},  {"cached_bytes", 101},   {"buffers_bytes", 0}};
        EXPECT_TRUE(SysmonSnapshot::validate(j).has_value());
    }
    {  // memory.buffers_bytes 为负数
        auto snap = make_snapshot();
        auto j = nlohmann::json(snap);
        j["memory"] = {{"total_bytes", 100}, {"available_bytes", 40}, {"used_bytes", 60},
                       {"used_ratio", 0.6},  {"cached_bytes", 0},     {"buffers_bytes", -1}};
        EXPECT_TRUE(SysmonSnapshot::validate(j).has_value());
    }
    {  // 不可用但缺 reason
        auto snap = make_snapshot();
        auto j = nlohmann::json(snap);
        j["availability"]["metrics"]["memory"].erase("reason");
        EXPECT_TRUE(SysmonSnapshot::validate(j).has_value());
    }
    {  // 允许 null 的位置之外出现 null（system.hostname）
        auto snap = make_snapshot();
        auto j = nlohmann::json(snap);
        j["system"]["hostname"] = nullptr;
        EXPECT_TRUE(SysmonSnapshot::validate(j).has_value());
    }
    {  // 未知字段忽略（前向兼容）
        auto snap = make_snapshot();
        auto j = nlohmann::json(snap);
        j["future_field"] = 1;
        EXPECT_EQ(SysmonSnapshot::validate(j), std::nullopt);
    }
    {  // availability 固定键集合缺一不可（契约 sysmon §2.5）
        auto snap = make_snapshot();
        auto j = nlohmann::json(snap);
        j["availability"]["metrics"].erase("network");
        EXPECT_TRUE(SysmonSnapshot::validate(j).has_value());
    }
    {  // 无 instance_id 帧的来源显式携带且固定为 dzsysmon（总则 §5）
        auto snap = make_snapshot();
        auto j = nlohmann::json(snap);
        j.erase("source");
        EXPECT_TRUE(SysmonSnapshot::validate(j).has_value());
        j = nlohmann::json(snap);
        j["source"] = "dzweb";
        EXPECT_TRUE(SysmonSnapshot::validate(j).has_value());
    }
    {  // cpu 必填键缺失（null 允许，键必须在）
        auto snap = make_snapshot();
        auto j = nlohmann::json(snap);
        j["cpu"].erase("load_average");
        EXPECT_TRUE(SysmonSnapshot::validate(j).has_value());
        j = nlohmann::json(snap);
        j["cpu"]["total"].erase("usage_ratio");
        EXPECT_TRUE(SysmonSnapshot::validate(j).has_value());
    }
    {  // available=true 时不得出现 reason（含 null）
        auto snap = make_snapshot();
        auto j = nlohmann::json(snap);
        j["availability"]["metrics"]["system"]["reason"] = nullptr;
        EXPECT_TRUE(SysmonSnapshot::validate(j).has_value());
    }
    {  // cpu.core_frequencies 键必须存在（null 允许，键必须在）
        auto snap = make_snapshot();
        auto j = nlohmann::json(snap);
        j["cpu"].erase("core_frequencies");
        EXPECT_TRUE(SysmonSnapshot::validate(j).has_value());
    }
    {  // cpu.core_frequencies 非 null 时必须是数组，条目 index 非负、mhz > 0 且为整数
        auto snap = make_snapshot();
        auto j = nlohmann::json(snap);
        j["cpu"]["core_frequencies"] = 0;
        EXPECT_TRUE(SysmonSnapshot::validate(j).has_value());
        j["cpu"]["core_frequencies"] = nlohmann::json::array({{{"index", 0}, {"mhz", 0}}});
        EXPECT_TRUE(SysmonSnapshot::validate(j).has_value());
        j["cpu"]["core_frequencies"] = nlohmann::json::array({{{"index", -1}, {"mhz", 3600}}});
        EXPECT_TRUE(SysmonSnapshot::validate(j).has_value());
        j["cpu"]["core_frequencies"] = nlohmann::json::array({{{"index", 0}, {"mhz", 1.5}}});
        EXPECT_TRUE(SysmonSnapshot::validate(j).has_value());
        j["cpu"]["core_frequencies"] = nlohmann::json::array({1});
        EXPECT_TRUE(SysmonSnapshot::validate(j).has_value());
    }
    {  // temperature 键必须存在（null 允许）；非 null 时 sensor 非空、celsius 为数字
        auto snap = make_snapshot();
        auto j = nlohmann::json(snap);
        j.erase("temperature");
        EXPECT_TRUE(SysmonSnapshot::validate(j).has_value());
        j = nlohmann::json(snap);
        j["temperature"] = 42;
        EXPECT_TRUE(SysmonSnapshot::validate(j).has_value());
        j["temperature"] = nlohmann::json::array({{{"sensor", ""}, {"celsius", 40.0}}});
        EXPECT_TRUE(SysmonSnapshot::validate(j).has_value());
        j["temperature"] = nlohmann::json::array({{{"sensor", "x"}, {"celsius", "hot"}}});
        EXPECT_TRUE(SysmonSnapshot::validate(j).has_value());
        j["temperature"] = nlohmann::json::array({{{"sensor", "x"}}});
        EXPECT_TRUE(SysmonSnapshot::validate(j).has_value());
    }
    {  // chip / label 为 additive 可选字段（#126）：缺失合法；存在时 chip 须非空、label 须为字符串
        auto snap = make_snapshot();
        // 旧版本发送方形状（无 chip / label）仍通过校验：新旧版本短暂并存不报错
        auto j = nlohmann::json(snap);
        j["temperature"] =
            nlohmann::json::array({{{"sensor", "coretemp#hwmon3:Core 0"}, {"celsius", 44.0}}});
        EXPECT_EQ(SysmonSnapshot::validate(j), std::nullopt);

        // chip 为空串是非法（芯片名缺失时采集层回退目录名，绝不产出空串）
        j["temperature"] = nlohmann::json::array(
            {{{"sensor", "x"}, {"chip", ""}, {"label", "Core 0"}, {"celsius", 44.0}}});
        EXPECT_TRUE(SysmonSnapshot::validate(j).has_value());

        // chip 非字符串非法
        j["temperature"] =
            nlohmann::json::array({{{"sensor", "x"}, {"chip", 1}, {"celsius", 44.0}}});
        EXPECT_TRUE(SysmonSnapshot::validate(j).has_value());

        // label 允空串（该通道没有标签是合法事实），但非字符串非法
        j["temperature"] = nlohmann::json::array(
            {{{"sensor", "x"}, {"chip", "acpitz"}, {"label", ""}, {"celsius", 27.8}}});
        EXPECT_EQ(SysmonSnapshot::validate(j), std::nullopt);
        j["temperature"][0]["label"] = 5;
        EXPECT_TRUE(SysmonSnapshot::validate(j).has_value());

        // sensor 是历史库维度键，帧内必须唯一（契约 sysmon §2.4/§7）；与 volumes/disk_io/
        // network 的标识唯一性校验同一口径。两条不同温度但同一 sensor 为非法。
        j["temperature"] =
            nlohmann::json::array({{{"sensor", "coretemp#hwmon3:Core 0"}, {"celsius", 44.0}},
                                   {{"sensor", "coretemp#hwmon3:Core 0"}, {"celsius", 45.0}}});
        const auto duplicate_error = SysmonSnapshot::validate(j);
        ASSERT_TRUE(duplicate_error.has_value());
        // err() 的统一形态是 `path | message`（日志/错误文案约定），不是空格分隔。
        EXPECT_EQ(*duplicate_error, "temperature[1].sensor | must be unique within the frame");
    }
}

// 配置：默认值合法、patch 合并生效、null/越界 patch 拒绝。
TEST(SysmonConfigTest, DefaultConfigValid) {
    const auto cfg = SysmonConfig::default_config();
    const auto j = nlohmann::json(cfg);
    ASSERT_EQ(SysmonConfig::validate(j), std::nullopt);
    EXPECT_EQ(j["sampling"]["measure_interval_ms"], 1000);
    EXPECT_EQ(j["realtime"]["push_interval_sec"], 5);
    // 契约 sysmon §3.1：A 组六项 + B 组（温度 / 每核频率）+ clock 共 9 项，全部必须出现在
    // 默认值里（clock 键 #296 新增，与 clock 段的 enabled 构成两层入口，关闭取或）。
    EXPECT_EQ(j["sampling"]["groups"].size(), 9u);
    for (const char* group : {"cpu", "memory", "swap", "volumes", "disk_io", "network", "clock"}) {
        EXPECT_TRUE(j["sampling"]["groups"][group].get<bool>()) << group;
    }
    // 契约 sysmon §3.1 / #124：`disk` 段只剩 `devices`，没有已删除的 `watch_paths`。
    EXPECT_EQ(j["disk"].size(), 1u);
    EXPECT_TRUE(j["disk"].contains("devices"));
    EXPECT_FALSE(j["disk"].contains("watch_paths"));
#if defined(_WIN32)
    // 契约 sysmon §3.1：Windows 上温度/每核频率不可靠，默认关闭。
    EXPECT_FALSE(j["sampling"]["groups"]["temperature"].get<bool>());
    EXPECT_FALSE(j["sampling"]["groups"]["cpu_frequency"].get<bool>());
#else
    // 契约 sysmon §3.1：Linux 默认开启 B 组（无传感器时由可用性映射报告不可用）。
    EXPECT_TRUE(j["sampling"]["groups"]["temperature"].get<bool>());
    EXPECT_TRUE(j["sampling"]["groups"]["cpu_frequency"].get<bool>());
#endif
}

TEST(SysmonConfigTest, ApplyPatchMergesAndValidates) {
    const auto current = nlohmann::json(SysmonConfig::default_config());
    const auto merged =
        SysmonConfig::apply_patch(current, {{"realtime", {{"push_interval_sec", 10}}}});
    EXPECT_EQ(merged["realtime"]["push_interval_sec"], 10);
    EXPECT_EQ(merged["sampling"]["measure_interval_ms"], 1000);  // 未提及字段保留

    // [[nodiscard]] 返回值在 EXPECT_THROW 中被丢弃：显式 (void) 规避 MSVC C4834
    // （Release /WX 下会升级为 C2220 错误）。
    EXPECT_THROW(
        (void)SysmonConfig::apply_patch(current, {{"realtime", {{"push_interval_sec", 0}}}}),
        std::runtime_error);
    EXPECT_THROW((void)SysmonConfig::apply_patch(current, {{"extra", nullptr}}),
                 std::runtime_error);
    EXPECT_THROW((void)SysmonConfig::apply_patch(current, nlohmann::json::array()),
                 std::runtime_error);
}

// #81 配置边界（契约 sysmon §3.1）：每个取值范围两端的**拒绝表**。
// 与已有用例（push_interval_sec=0、任意 null、非 object patch）互补，不重复。
TEST(SysmonConfigTest, RejectsEveryOutOfRangeConfigField) {
    const auto current = nlohmann::json(SysmonConfig::default_config());
    const struct {
        const char* label;
        nlohmann::json patch;
    } rejected[] = {
        {"measure_interval_ms below", nlohmann::json{{"sampling", {{"measure_interval_ms", 99}}}}},
        {"measure_interval_ms above",
         nlohmann::json{{"sampling", {{"measure_interval_ms", 60001}}}}},
        {"record_interval_sec below", nlohmann::json{{"sampling", {{"record_interval_sec", 0}}}}},
        {"record_interval_sec above",
         nlohmann::json{{"sampling", {{"record_interval_sec", 86401}}}}},
        {"phase_offset_sec below", nlohmann::json{{"sampling", {{"phase_offset_sec", -1}}}}},
        {"phase_offset_sec above", nlohmann::json{{"sampling", {{"phase_offset_sec", 86401}}}}},
        {"push_interval_sec above", nlohmann::json{{"realtime", {{"push_interval_sec", 3601}}}}},
        // 百分比阈值：四个字段各自的两端越界（闭区间 [0,100]）。
        {"cpu_sustain_used_pct below",
         nlohmann::json{{"thresholds", {{"cpu_sustain_used_pct", -0.1}}}}},
        {"cpu_sustain_used_pct above",
         nlohmann::json{{"thresholds", {{"cpu_sustain_used_pct", 100.1}}}}},
        {"memory_used_pct below", nlohmann::json{{"thresholds", {{"memory_used_pct", -0.1}}}}},
        {"memory_used_pct above", nlohmann::json{{"thresholds", {{"memory_used_pct", 100.1}}}}},
        {"swap_used_pct below", nlohmann::json{{"thresholds", {{"swap_used_pct", -0.1}}}}},
        {"swap_used_pct above", nlohmann::json{{"thresholds", {{"swap_used_pct", 100.1}}}}},
        {"volume_free_pct below", nlohmann::json{{"thresholds", {{"volume_free_pct", -0.1}}}}},
        {"volume_free_pct above", nlohmann::json{{"thresholds", {{"volume_free_pct", 100.1}}}}},
        {"cpu_sustain_samples below", nlohmann::json{{"thresholds", {{"cpu_sustain_samples", 0}}}}},
        {"cpu_sustain_samples above",
         nlohmann::json{{"thresholds", {{"cpu_sustain_samples", 3601}}}}},
        {"log_repeat_sec below", nlohmann::json{{"thresholds", {{"log_repeat_sec", -1}}}}},
        {"log_repeat_sec above", nlohmann::json{{"thresholds", {{"log_repeat_sec", 86401}}}}},
        {"raw_retention_hours below", nlohmann::json{{"history", {{"raw_retention_hours", 0}}}}},
        {"raw_retention_hours above", nlohmann::json{{"history", {{"raw_retention_hours", 721}}}}},
        {"max_retention_days below", nlohmann::json{{"history", {{"max_retention_days", 0}}}}},
        {"max_retention_days above", nlohmann::json{{"history", {{"max_retention_days", 3651}}}}},
        {"max_bytes negative", nlohmann::json{{"history", {{"max_bytes", -1}}}}},
        {"groups value not bool", nlohmann::json{{"sampling", {{"groups", {{"cpu", 1}}}}}}},
        {"groups value string",
         nlohmann::json{{"sampling", {{"groups", {{"temperature", "on"}}}}}}},
        {"devices element empty", nlohmann::json{{"disk", {{"devices", {""}}}}}},
        // 任意位置 null 非法（general §8）：根、段、嵌套键、数组元素。
        {"patch root null", nlohmann::json(nullptr)},
        {"section null", nlohmann::json{{"disk", nullptr}}},
        {"nested config key null", nlohmann::json{{"sampling", {{"groups", {{"cpu", nullptr}}}}}}},
        {"nested array element null", nlohmann::json{{"disk", {{"devices", {nullptr}}}}}},
    };
    for (const auto& item : rejected) {
        EXPECT_THROW((void)SysmonConfig::apply_patch(current, item.patch), std::runtime_error)
            << item.label;
    }
}

// #81 配置边界：闭区间端点必须**接受**（只拒绝越界值，不得把合法边界当非法）。
TEST(SysmonConfigTest, AcceptsConfigBoundaryValues) {
    const auto current = nlohmann::json(SysmonConfig::default_config());
    const struct {
        const char* label;
        nlohmann::json patch;
    } accepted[] = {
        {"measure_interval_ms lower", nlohmann::json{{"sampling", {{"measure_interval_ms", 100}}}}},
        {"measure_interval_ms upper",
         nlohmann::json{{"sampling", {{"measure_interval_ms", 60000}}}}},
        {"record_interval_sec lower", nlohmann::json{{"sampling", {{"record_interval_sec", 1}}}}},
        {"record_interval_sec upper",
         nlohmann::json{{"sampling", {{"record_interval_sec", 86400}}}}},
        {"phase_offset_sec lower", nlohmann::json{{"sampling", {{"phase_offset_sec", 0}}}}},
        {"phase_offset_sec upper", nlohmann::json{{"sampling", {{"phase_offset_sec", 86400}}}}},
        {"push_interval_sec lower", nlohmann::json{{"realtime", {{"push_interval_sec", 1}}}}},
        {"push_interval_sec upper", nlohmann::json{{"realtime", {{"push_interval_sec", 3600}}}}},
        {"thresholds lower", nlohmann::json{{"thresholds",
                                             {{"cpu_sustain_used_pct", 0.0},
                                              {"memory_used_pct", 0.0},
                                              {"swap_used_pct", 0.0},
                                              {"volume_free_pct", 0.0}}}}},
        {"thresholds upper", nlohmann::json{{"thresholds",
                                             {{"cpu_sustain_used_pct", 100.0},
                                              {"memory_used_pct", 100.0},
                                              {"swap_used_pct", 100.0},
                                              {"volume_free_pct", 100.0}}}}},
        {"cpu_sustain_samples lower", nlohmann::json{{"thresholds", {{"cpu_sustain_samples", 1}}}}},
        {"cpu_sustain_samples upper",
         nlohmann::json{{"thresholds", {{"cpu_sustain_samples", 3600}}}}},
        {"log_repeat_sec lower", nlohmann::json{{"thresholds", {{"log_repeat_sec", 0}}}}},
        {"log_repeat_sec upper", nlohmann::json{{"thresholds", {{"log_repeat_sec", 86400}}}}},
        {"raw_retention_hours lower", nlohmann::json{{"history", {{"raw_retention_hours", 1}}}}},
        {"raw_retention_hours upper", nlohmann::json{{"history", {{"raw_retention_hours", 720}}}}},
        {"max_retention_days lower", nlohmann::json{{"history", {{"max_retention_days", 1}}}}},
        {"max_retention_days upper", nlohmann::json{{"history", {{"max_retention_days", 3650}}}}},
        {"max_bytes zero", nlohmann::json{{"history", {{"max_bytes", 0}}}}},
        {"groups bool false", nlohmann::json{{"sampling", {{"groups", {{"cpu", false}}}}}}},
        {"empty arrays", nlohmann::json{{"disk", {{"devices", nlohmann::json::array()}}}}},
        {"unknown field ignored", nlohmann::json{{"unknown_section", {{"x", 1}}}}},
        {"empty patch", nlohmann::json::object()},
    };
    for (const auto& item : accepted) {
        EXPECT_NO_THROW((void)SysmonConfig::apply_patch(current, item.patch)) << item.label;
    }
}

// #81 配置边界：端点值必须**按原值**进入生效配置——只放行但钳制/丢弃也算失败
// （上一个用例只证明"不抛"，会放过一个静默钳制的实现）。
TEST(SysmonConfigTest, BoundaryValuesRoundTripThroughTypedConfig) {
    const auto current = nlohmann::json(SysmonConfig::default_config());
    // 每个字段取一个端点（上下界交替，覆盖两个方向）。
    const auto patch = nlohmann::json{
        {"sampling",
         {{"measure_interval_ms", 60000},
          {"record_interval_sec", 1},
          {"phase_offset_sec", 86400},
          {"groups", {{"cpu", false}, {"temperature", false}}}}},
        {"disk", {{"devices", nlohmann::json::array({"sda"})}}},
        {"network", {{"hide_virtual", false}}},
        {"history",
         {{"enabled", false},
          {"raw_retention_hours", 1},
          {"max_retention_days", 3650},
          {"max_bytes", 0}}},
        {"realtime", {{"push_interval_sec", 3600}}},
        {"thresholds",
         {{"cpu_sustain_used_pct", 0.0},
          {"cpu_sustain_samples", 3600},
          {"memory_used_pct", 100.0},
          {"swap_used_pct", 0.0},
          {"volume_free_pct", 100.0},
          {"log_repeat_sec", 86400}}},
    };
    const SysmonConfig typed = SysmonConfig::apply_patch(current, patch).get<SysmonConfig>();

    EXPECT_EQ(typed.sampling.measure_interval_ms, 60000);
    EXPECT_EQ(typed.sampling.record_interval_sec, 1);
    EXPECT_EQ(typed.sampling.phase_offset_sec, 86400);
    EXPECT_EQ(typed.sampling.groups.at("cpu"), false);
    EXPECT_EQ(typed.sampling.groups.at("temperature"), false);
    ASSERT_EQ(typed.disk.devices.size(), 1U);
    EXPECT_EQ(typed.disk.devices[0], "sda");
    EXPECT_FALSE(typed.network.hide_virtual);
    EXPECT_FALSE(typed.history.enabled);
    EXPECT_EQ(typed.history.raw_retention_hours, 1);
    EXPECT_EQ(typed.history.max_retention_days, 3650);
    EXPECT_EQ(typed.history.max_bytes, 0U);
    EXPECT_EQ(typed.realtime.push_interval_sec, 3600);
    EXPECT_DOUBLE_EQ(typed.thresholds.cpu_sustain_used_pct, 0.0);
    EXPECT_EQ(typed.thresholds.cpu_sustain_samples, 3600);
    EXPECT_DOUBLE_EQ(typed.thresholds.memory_used_pct, 100.0);
    EXPECT_DOUBLE_EQ(typed.thresholds.swap_used_pct, 0.0);
    EXPECT_DOUBLE_EQ(typed.thresholds.volume_free_pct, 100.0);
    EXPECT_EQ(typed.thresholds.log_repeat_sec, 86400);
}

// #123 契约 sysmon §3.1：阈值段的键集合已收敛——`log_repeat_sec` 必填，
// 旧段名 `alerts` 与已删除的 `volume_free_bytes` / `cooldown_sec` 不再是阈值来源。
TEST(SysmonConfigTest, ThresholdsSectionRequiresNewKeysAndIgnoresRemovedOnes) {
    const auto current = nlohmann::json(SysmonConfig::default_config());

    // 默认配置本身就是新形状（没有 alerts 段，也没有已删除的键）。
    EXPECT_TRUE(current.contains("thresholds"));
    EXPECT_FALSE(current.contains("alerts"));
    EXPECT_FALSE(current["thresholds"].contains("volume_free_bytes"));
    EXPECT_FALSE(current["thresholds"].contains("cooldown_sec"));
    EXPECT_EQ(current["thresholds"]["log_repeat_sec"], 600);
    EXPECT_DOUBLE_EQ(current["thresholds"]["volume_free_pct"].get<double>(), 10.0);

    // 缺 `log_repeat_sec` 的全量配置非法（必填键）：拿旧形状冒充新段会被拒绝。
    auto legacy_shaped = current;
    legacy_shaped["thresholds"].erase("log_repeat_sec");
    legacy_shaped["thresholds"]["volume_free_bytes"] = 1'073'741'824;
    legacy_shaped["thresholds"]["cooldown_sec"] = 600;
    const auto error = SysmonConfig::validate(legacy_shaped);
    ASSERT_TRUE(error.has_value());
    EXPECT_NE(error->find("log_repeat_sec"), std::string::npos);

    // 已删除的键若作为未知字段出现则被忽略（总则 §8），不改变生效值。
    const auto merged = SysmonConfig::apply_patch(
        current, {{"thresholds", {{"volume_free_bytes", 0}, {"cooldown_sec", 0}}}});
    const SysmonConfig typed = merged.get<SysmonConfig>();
    EXPECT_EQ(typed.thresholds.log_repeat_sec, 600);
    EXPECT_FALSE(nlohmann::json(typed)["thresholds"].contains("volume_free_bytes"));
}

// ===== #296：clock 配置段（契约 sysmon §3.1 `clock`）=====

// 契约 sysmon §3.1：`clock` 段是第七个业务段，默认值即零配置可用；
// 三个时间阈值住本段（与探测参数同属一个功能单元，ADR 0047），而资源类阈值在 `thresholds`。
TEST(SysmonConfigTest, ClockSectionDefaultsAreContractValues) {
    const auto cfg = SysmonConfig::default_config();
    const auto j = nlohmann::json(cfg);
    ASSERT_EQ(SysmonConfig::validate(j), std::nullopt);

    ASSERT_TRUE(j.contains("clock"));
    const auto& clock = j["clock"];
    EXPECT_TRUE(clock["enabled"].get<bool>());
    // 默认 3 台国内可达服务器（顺序即探测顺序）
    EXPECT_EQ(clock["servers"],
              nlohmann::json::array({"ntp.aliyun.com", "ntp.tencent.com", "cn.pool.ntp.org"}));
    // 默认 5 个在岗时刻（盘前/盘中/盘后）
    EXPECT_EQ(clock["probe_times"],
              nlohmann::json::array({"08:30", "12:30", "15:30", "18:00", "20:30"}));
    EXPECT_EQ(clock["probe_timeout_ms"], 1500);
    EXPECT_EQ(clock["manual_min_interval_sec"], 10);
    EXPECT_EQ(clock["offset_warn_ms"], 100);
    EXPECT_EQ(clock["offset_error_ms"], 1000);
    EXPECT_EQ(clock["bound_alarm_ms"], 200);
    // 三个时间阈值**不在** thresholds 段（契约 §3.1 明文分工）。
    for (const char* key : {"offset_warn_ms", "offset_error_ms", "bound_alarm_ms"}) {
        EXPECT_FALSE(j["thresholds"].contains(key)) << key;
    }
    // `sampling.groups` 新增 `clock` 键，默认开（两层入口之一，§3.1.1）。
    EXPECT_EQ(j["sampling"]["groups"].size(), 9u);
    EXPECT_TRUE(j["sampling"]["groups"]["clock"].get<bool>());
}

// 契约 sysmon §3.1：`probe_times` 元素必须是合法 HH:MM（两位小时 + 两位分钟，00:00–23:59）。
// AC 明确反例：`25:00` / `8:3` / 空串，全部必须 SET 失败（校验错误消息含字段路径）。
TEST(SysmonConfigTest, RejectsMalformedProbeTimes) {
    const auto current = nlohmann::json(SysmonConfig::default_config());
    for (const char* bad :
         {"25:00", "8:3", "", "24:00", "23:60", "8:30", "08:3", "0830", "aa:bb"}) {
        const auto patch = nlohmann::json{{"clock", {{"probe_times", {bad}}}}};
        try {
            (void)SysmonConfig::apply_patch(current, patch);
            FAIL() << "expected rejection for probe_times element: " << bad;
        } catch (const std::runtime_error& e) {
            EXPECT_NE(std::string(e.what()).find("clock.probe_times"), std::string::npos)
                << "element=" << bad << " message=" << e.what();
        }
    }
}

// 契约 sysmon §3.1：`probe_times` 空数组是**合法**配置（= 关闭定时探测，启动首次探测与
// 手动查询仍执行）。与 `servers` 空数组相反——后者非法（「无服务器可探」与「尚未探测」
// 在快照里不可区分，§3.1 明文）。
TEST(SysmonConfigTest, AcceptsEmptyProbeTimesButRejectsEmptyServers) {
    const auto current = nlohmann::json(SysmonConfig::default_config());

    const auto merged =
        SysmonConfig::apply_patch(current, {{"clock", {{"probe_times", nlohmann::json::array()}}}});
    EXPECT_TRUE(merged["clock"]["probe_times"].empty());

    EXPECT_THROW((void)SysmonConfig::apply_patch(
                     current, {{"clock", {{"servers", nlohmann::json::array()}}}}),
                 std::runtime_error);
    EXPECT_THROW((void)SysmonConfig::apply_patch(
                     current, {{"clock", {{"servers", nlohmann::json::array({""})}}}}),
                 std::runtime_error);
}

// 契约 sysmon §3.1：`offset_error_ms` 必须**严格大于** `offset_warn_ms`——
// 反了会让 warning 档永不出现（或 error 先命中），两个档位互斥却同时存在，是静默的语义崩塌。
// AC 明确要求：`offset_error_ms <= offset_warn_ms` 时 SET 失败。
TEST(SysmonConfigTest, RejectsOffsetErrorNotGreaterThanWarn) {
    const auto current = nlohmann::json(SysmonConfig::default_config());
    const struct {
        const char* label;
        nlohmann::json patch;
    } rejected[] = {
        {"equal", nlohmann::json{{"clock", {{"offset_warn_ms", 500}, {"offset_error_ms", 500}}}}},
        {"error below warn",
         nlohmann::json{{"clock", {{"offset_warn_ms", 500}, {"offset_error_ms", 400}}}}},
        // 只改一个也要按**合并后**的配置判：warn 抬到超过默认 error（1000）即非法。
        {"warn above default error", nlohmann::json{{"clock", {{"offset_warn_ms", 1500}}}}},
        {"error below default warn", nlohmann::json{{"clock", {{"offset_error_ms", 50}}}}},
    };
    for (const auto& item : rejected) {
        try {
            (void)SysmonConfig::apply_patch(current, item.patch);
            FAIL() << "expected rejection: " << item.label;
        } catch (const std::runtime_error& e) {
            EXPECT_NE(std::string(e.what()).find("offset_error_ms"), std::string::npos)
                << "label=" << item.label << " message=" << e.what();
        }
    }
}

// 契约 sysmon §3.1 `clock` 段：每个字段的取值范围两端的**拒绝表**。
TEST(SysmonConfigTest, RejectsEveryOutOfRangeClockField) {
    const auto current = nlohmann::json(SysmonConfig::default_config());
    const struct {
        const char* label;
        nlohmann::json patch;
    } rejected[] = {
        {"probe_timeout_ms below", nlohmann::json{{"clock", {{"probe_timeout_ms", 99}}}}},
        {"probe_timeout_ms above", nlohmann::json{{"clock", {{"probe_timeout_ms", 10001}}}}},
        {"manual_min_interval_sec below",
         nlohmann::json{{"clock", {{"manual_min_interval_sec", -1}}}}},
        {"manual_min_interval_sec above",
         nlohmann::json{{"clock", {{"manual_min_interval_sec", 3601}}}}},
        {"offset_warn_ms below", nlohmann::json{{"clock", {{"offset_warn_ms", 0}}}}},
        {"offset_warn_ms above", nlohmann::json{{"clock", {{"offset_warn_ms", 60001}}}}},
        {"offset_error_ms above", nlohmann::json{{"clock", {{"offset_error_ms", 600001}}}}},
        {"bound_alarm_ms below", nlohmann::json{{"clock", {{"bound_alarm_ms", 0}}}}},
        {"bound_alarm_ms above", nlohmann::json{{"clock", {{"bound_alarm_ms", 60001}}}}},
        {"enabled not bool", nlohmann::json{{"clock", {{"enabled", 1}}}}},
        {"servers not array", nlohmann::json{{"clock", {{"servers", "ntp.aliyun.com"}}}}},
        {"servers element not string", nlohmann::json{{"clock", {{"servers", {1}}}}}},
        {"probe_times not array", nlohmann::json{{"clock", {{"probe_times", "08:30"}}}}},
        {"probe_times element not string", nlohmann::json{{"clock", {{"probe_times", {830}}}}}},
        {"probe_timeout_ms not integer", nlohmann::json{{"clock", {{"probe_timeout_ms", 1500.5}}}}},
    };
    for (const auto& item : rejected) {
        EXPECT_THROW((void)SysmonConfig::apply_patch(current, item.patch), std::runtime_error)
            << item.label;
    }
}

// 契约 sysmon §3.1：闭区间端点必须**接受**（只拒绝越界值，不得把合法边界当非法）。
TEST(SysmonConfigTest, AcceptsClockBoundaryValues) {
    const auto current = nlohmann::json(SysmonConfig::default_config());
    const struct {
        const char* label;
        nlohmann::json patch;
    } accepted[] = {
        {"probe_timeout_ms lower", nlohmann::json{{"clock", {{"probe_timeout_ms", 100}}}}},
        {"probe_timeout_ms upper", nlohmann::json{{"clock", {{"probe_timeout_ms", 10000}}}}},
        {"manual_min_interval_sec lower (0 = unlimited)",
         nlohmann::json{{"clock", {{"manual_min_interval_sec", 0}}}}},
        {"manual_min_interval_sec upper",
         nlohmann::json{{"clock", {{"manual_min_interval_sec", 3600}}}}},
        {"offset_warn_ms lower", nlohmann::json{{"clock", {{"offset_warn_ms", 1}}}}},
        {"offset_warn_ms upper (with raised error)",
         nlohmann::json{{"clock", {{"offset_warn_ms", 60000}, {"offset_error_ms", 600000}}}}},
        {"offset_error_ms upper",
         nlohmann::json{{"clock", {{"offset_warn_ms", 100}, {"offset_error_ms", 600000}}}}},
        {"bound_alarm_ms lower", nlohmann::json{{"clock", {{"bound_alarm_ms", 1}}}}},
        {"bound_alarm_ms upper", nlohmann::json{{"clock", {{"bound_alarm_ms", 60000}}}}},
        {"probe_times boundaries",
         nlohmann::json{{"clock", {{"probe_times", {"00:00", "23:59"}}}}}},
        {"probe_times empty (disables scheduling)",
         nlohmann::json{{"clock", {{"probe_times", nlohmann::json::array()}}}}},
        {"enabled false", nlohmann::json{{"clock", {{"enabled", false}}}}},
    };
    for (const auto& item : accepted) {
        EXPECT_NO_THROW((void)SysmonConfig::apply_patch(current, item.patch)) << item.label;
    }
}

// #296 配置边界：clock 段端点值必须**按原值**进入生效配置（只放行但钳制/丢弃也算失败）。
TEST(SysmonConfigTest, ClockBoundaryValuesRoundTripThroughTypedConfig) {
    const auto current = nlohmann::json(SysmonConfig::default_config());
    const auto patch = nlohmann::json{
        {"clock",
         {{"enabled", false},
          {"servers", nlohmann::json::array({"10.0.0.1", "ntp.example.com"})},
          {"probe_times", nlohmann::json::array({"00:00", "23:59"})},
          {"probe_timeout_ms", 10000},
          {"manual_min_interval_sec", 0},
          {"offset_warn_ms", 60000},
          {"offset_error_ms", 600000},
          {"bound_alarm_ms", 1}}},
    };
    const SysmonConfig typed = SysmonConfig::apply_patch(current, patch).get<SysmonConfig>();

    EXPECT_FALSE(typed.clock.enabled);
    ASSERT_EQ(typed.clock.servers.size(), 2U);
    EXPECT_EQ(typed.clock.servers[0], "10.0.0.1");
    ASSERT_EQ(typed.clock.probe_times.size(), 2U);
    EXPECT_EQ(typed.clock.probe_times[0], "00:00");
    EXPECT_EQ(typed.clock.probe_times[1], "23:59");
    EXPECT_EQ(typed.clock.probe_timeout_ms, 10000);
    EXPECT_EQ(typed.clock.manual_min_interval_sec, 0);
    EXPECT_EQ(typed.clock.offset_warn_ms, 60000);
    EXPECT_EQ(typed.clock.offset_error_ms, 600000);
    EXPECT_EQ(typed.clock.bound_alarm_ms, 1);
}

// 契约 sysmon §2.5：Windows 平台描述必须含 build 号（区分 Win10/Win11）。
TEST(SysmonSnapshotValidateTest, WindowsDescriptionMustIncludeBuild) {
    auto snap = make_snapshot();
    auto j = nlohmann::json(snap);
    j["platform"]["family"] = "windows";
    j["platform"]["version"] = "Windows 10 Pro";
    j["platform"]["kernel"] = "10.0.19045";
    j["platform"]["build"] = 19045;
    j["availability"]["platform_description"] = "Windows 10 Pro (build 19045)";
    EXPECT_EQ(SysmonSnapshot::validate(j), std::nullopt);

    j["availability"]["platform_description"] = "Windows 10 Pro";
    EXPECT_TRUE(SysmonSnapshot::validate(j).has_value());
}

// ===== #75：卷与共享内存目录 =====

/// 契约 sysmon §2.4：读不到的卷必须输出 available=false + reason，且三个容量字段为 null。
TEST(SysmonSnapshotValidateTest, AcceptsVolumeUnavailableWithNullCapacities) {
    auto snap = make_snapshot();
    auto j = nlohmann::json(snap);
    j["volumes"] = nlohmann::json::array({{{"mount", "/data"},
                                           {"available", false},
                                           {"total_bytes", nullptr},
                                           {"used_bytes", nullptr},
                                           {"used_ratio", nullptr},
                                           {"reason", "no_permission"}}});
    j["availability"]["metrics"]["volumes"] = {{"available", true}};
    EXPECT_EQ(SysmonSnapshot::validate(j), std::nullopt);
}

/// 契约 sysmon §7：available=false 的卷不得用 0 冒充容量，且必须给 reason。
TEST(SysmonSnapshotValidateTest, RejectsUnavailableVolumeWithZeroCapacities) {
    auto snap = make_snapshot();
    auto j = nlohmann::json(snap);
    j["volumes"] = nlohmann::json::array({{{"mount", "/data"},
                                           {"available", false},
                                           {"total_bytes", 0},
                                           {"used_bytes", 0},
                                           {"used_ratio", nullptr},
                                           {"reason", "no_permission"}}});
    j["availability"]["metrics"]["volumes"] = {{"available", true}};
    // 读不到不是 0：这是本票最核心的协议约束（契约 sysmon §2.4）。
    EXPECT_TRUE(SysmonSnapshot::validate(j).has_value());
}

TEST(SysmonSnapshotValidateTest, RejectsUnavailableVolumeWithoutReason) {
    auto snap = make_snapshot();
    auto j = nlohmann::json(snap);
    j["volumes"] = nlohmann::json::array({{{"mount", "/data"},
                                           {"available", false},
                                           {"total_bytes", nullptr},
                                           {"used_bytes", nullptr},
                                           {"used_ratio", nullptr}}});
    j["availability"]["metrics"]["volumes"] = {{"available", true}};
    EXPECT_TRUE(SysmonSnapshot::validate(j).has_value());
}

/// 契约 sysmon §7：可读卷的容量自洽（used ≤ total、比率在 [0,1]）、不得出现 reason。
TEST(SysmonSnapshotValidateTest, RejectsInconsistentReadableVolumes) {
    {  // used > total
        auto snap = make_snapshot();
        auto j = nlohmann::json(snap);
        j["volumes"] = nlohmann::json::array({{{"mount", "/data"},
                                               {"available", true},
                                               {"total_bytes", 100},
                                               {"used_bytes", 150},
                                               {"used_ratio", 0.5}}});
        EXPECT_TRUE(SysmonSnapshot::validate(j).has_value());
    }
    {  // 比率越界
        auto snap = make_snapshot();
        auto j = nlohmann::json(snap);
        j["volumes"] = nlohmann::json::array({{{"mount", "/data"},
                                               {"available", true},
                                               {"total_bytes", 100},
                                               {"used_bytes", 50},
                                               {"used_ratio", 1.5}}});
        EXPECT_TRUE(SysmonSnapshot::validate(j).has_value());
    }
    {  // available=true 却带 reason
        auto snap = make_snapshot();
        auto j = nlohmann::json(snap);
        j["volumes"] = nlohmann::json::array({{{"mount", "/data"},
                                               {"available", true},
                                               {"total_bytes", 100},
                                               {"used_bytes", 50},
                                               {"used_ratio", 0.5},
                                               {"reason", "collect_failed"}}});
        EXPECT_TRUE(SysmonSnapshot::validate(j).has_value());
    }
    {  // 挂载点重复
        auto snap = make_snapshot();
        auto j = nlohmann::json(snap);
        const nlohmann::json volume = {{"mount", "/data"},
                                       {"available", true},
                                       {"total_bytes", 100},
                                       {"used_bytes", 50},
                                       {"used_ratio", 0.5}};
        j["volumes"] = nlohmann::json::array({volume, volume});
        EXPECT_TRUE(SysmonSnapshot::validate(j).has_value());
    }
}

/// 契约 sysmon §2.4：shm_dir 目录不可读时整个对象为 null，不得输出全 0 的对象。
TEST(SysmonSnapshotValidateTest, AcceptsShmDirZeroWhenDirectoryIsEmpty) {
    auto snap = make_snapshot();
    auto j = nlohmann::json(snap);
    // 空目录是真实事实：total_bytes=0 + page_files=0 + oldest_file_age_sec=null 合法。
    j["shm_dir"] = {{"path", "/srv/dztrader/shm"},
                    {"total_bytes", 0},
                    {"page_files", 0},
                    {"oldest_file_age_sec", nullptr}};
    j["availability"]["metrics"]["shm_dir"] = {{"available", true}};
    EXPECT_EQ(SysmonSnapshot::validate(j), std::nullopt);
}

TEST(SysmonSnapshotValidateTest, RejectsNegativeShmDirAge) {
    auto snap = make_snapshot();
    auto j = nlohmann::json(snap);
    j["shm_dir"] = {{"path", "/srv/dztrader/shm"},
                    {"total_bytes", 10},
                    {"page_files", 1},
                    {"oldest_file_age_sec", -5}};
    j["availability"]["metrics"]["shm_dir"] = {{"available", true}};
    EXPECT_TRUE(SysmonSnapshot::validate(j).has_value());
}

/// 序列化往返：卷/shm 目录的手写 to_json/from_json 不得丢字段或改键名。
TEST(SysmonSnapshotJsonTest, DiskDomainsRoundTrip) {
    SysmonVolumeInfo volume;
    volume.mount = "C:\\";
    volume.available = false;
    volume.reason = "no_permission";
    const auto volume_json = nlohmann::json(volume);
    EXPECT_EQ(volume_json["mount"], "C:\\");
    EXPECT_FALSE(volume_json["available"].get<bool>());
    EXPECT_TRUE(volume_json["total_bytes"].is_null());
    EXPECT_TRUE(volume_json["used_bytes"].is_null());
    EXPECT_TRUE(volume_json["used_ratio"].is_null());
    EXPECT_EQ(volume_json["reason"], "no_permission");
    const auto volume_back = volume_json.get<SysmonVolumeInfo>();
    EXPECT_EQ(volume_back.mount, "C:\\");
    EXPECT_FALSE(volume_back.available);
    EXPECT_FALSE(volume_back.total_bytes.has_value());
    ASSERT_TRUE(volume_back.reason.has_value());
    EXPECT_EQ(*volume_back.reason, "no_permission");
}

// ===== #76：每物理盘 I/O（契约 sysmon §2.4、§7）=====

/// 序列化：disk_io[] 的键名与可空语义必须与契约一致（null = 计数器不可用而非 0）。
TEST(SysmonSnapshotJsonTest, DiskIoInfoSerializationKeepsContractKeys) {
    SysmonDiskIoInfo disk;
    disk.device = "PhysicalDrive0";
    disk.read_bytes_per_sec = 1'000'000.0;
    disk.write_bytes_per_sec = std::nullopt;
    disk.read_iops = 15.0;
    disk.write_iops = 5.0;
    disk.latency_ms = std::nullopt;
    disk.queue_depth = 3.0;
    disk.utilization = 0.5;

    const auto json = nlohmann::json(disk);
    EXPECT_EQ(json["device"], "PhysicalDrive0");
    EXPECT_DOUBLE_EQ(json["read_bytes_per_sec"].get<double>(), 1'000'000.0);
    // 计数器不可用的字段必须显式 null（不得省略、不得用 0）。
    EXPECT_TRUE(json["write_bytes_per_sec"].is_null());
    EXPECT_TRUE(json["latency_ms"].is_null());
    EXPECT_DOUBLE_EQ(json["utilization"].get<double>(), 0.5);

    // 首次采样：设备条目存在、派生字段全 null，是通过契约校验的合法形状。
    auto snap = make_snapshot();
    auto j = nlohmann::json(snap);
    SysmonDiskIoInfo first_frame;
    first_frame.device = "sda";
    j["disk_io"] = nlohmann::json::array({nlohmann::json(first_frame)});
    j["availability"]["metrics"]["disk_io"] = {{"available", true}};
    EXPECT_EQ(SysmonSnapshot::validate(j), std::nullopt);
}

TEST(SysmonSnapshotValidateTest, AcceptsDiskIoEntries) {
    auto snap = make_snapshot();
    auto j = nlohmann::json(snap);
    j["disk_io"] = nlohmann::json::array({{{"device", "sda"},
                                           {"read_bytes_per_sec", 1'000'000.0},
                                           {"write_bytes_per_sec", 0.0},
                                           {"read_iops", 15.0},
                                           {"write_iops", 5.0},
                                           {"latency_ms", 1.25},
                                           {"queue_depth", 3.0},
                                           {"utilization", 0.5}},
                                          {{"device", "nvme0n1"},
                                           {"read_bytes_per_sec", nullptr},
                                           {"write_bytes_per_sec", nullptr},
                                           {"read_iops", nullptr},
                                           {"write_iops", nullptr},
                                           {"latency_ms", nullptr},
                                           {"queue_depth", nullptr},
                                           {"utilization", nullptr}}});
    j["availability"]["metrics"]["disk_io"] = {{"available", true}};
    EXPECT_EQ(SysmonSnapshot::validate(j), std::nullopt);
}

TEST(SysmonSnapshotValidateTest, RejectsInvalidDiskIoEntries) {
    const auto with_disk = [](const nlohmann::json& entry) {
        auto snap = make_snapshot();
        auto j = nlohmann::json(snap);
        j["disk_io"] = nlohmann::json::array({entry});
        j["availability"]["metrics"]["disk_io"] = {{"available", true}};
        return j;
    };
    const auto valid_entry = nlohmann::json{
        {"device", "sda"},    {"read_bytes_per_sec", 1.0}, {"write_bytes_per_sec", nullptr},
        {"read_iops", 1.0},   {"write_iops", nullptr},     {"latency_ms", nullptr},
        {"queue_depth", 0.0}, {"utilization", 0.5}};

    {  // utilization 是比率：[0,1] 之外非法
        auto entry = valid_entry;
        entry["utilization"] = 1.5;
        EXPECT_TRUE(SysmonSnapshot::validate(with_disk(entry)).has_value());
        entry["utilization"] = -0.1;
        EXPECT_TRUE(SysmonSnapshot::validate(with_disk(entry)).has_value());
    }
    {  // 速率/延迟/队列深度为负数非法
        for (const char* key : {"read_bytes_per_sec", "write_bytes_per_sec", "read_iops",
                                "write_iops", "latency_ms", "queue_depth"}) {
            auto entry = valid_entry;
            entry[key] = -1;
            EXPECT_TRUE(SysmonSnapshot::validate(with_disk(entry)).has_value()) << key;
        }
    }
    {  // device 必须非空
        auto entry = valid_entry;
        entry["device"] = "";
        EXPECT_TRUE(SysmonSnapshot::validate(with_disk(entry)).has_value());
        entry.erase("device");
        EXPECT_TRUE(SysmonSnapshot::validate(with_disk(entry)).has_value());
    }
    {  // 非 null 时必须是数字
        auto entry = valid_entry;
        entry["read_iops"] = "fast";
        EXPECT_TRUE(SysmonSnapshot::validate(with_disk(entry)).has_value());
    }
    {  // disk_io 非 null 时必须是数组
        auto snap = make_snapshot();
        auto j = nlohmann::json(snap);
        j["disk_io"] = 42;
        EXPECT_TRUE(SysmonSnapshot::validate(j).has_value());
    }
    {  // 同一帧内 device 唯一（契约 sysmon §2.4、§7）
        auto snap = make_snapshot();
        auto j = nlohmann::json(snap);
        j["disk_io"] = nlohmann::json::array({valid_entry, valid_entry});
        j["availability"]["metrics"]["disk_io"] = {{"available", true}};
        EXPECT_TRUE(SysmonSnapshot::validate(j).has_value());
    }
}

}  // namespace
}  // namespace dztrader::platform
