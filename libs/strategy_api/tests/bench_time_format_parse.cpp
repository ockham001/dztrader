/**
 * @file bench_time_format_parse.cpp
 * @brief Time 文本化/解析 vs 标准库同形态路径的 report-only 对比基准（issue #659，ADR 0075）
 *
 * 量的是同一件事的两种实现，两侧输入相同、输出同形：
 *
 * - **格式化**：`Time::to_string(fmt)` vs `std::vformat("{:" + fmt + "}", std::chrono::seconds)`
 * - **解析**：`Time::from_string(text, fmt)` vs `std::istringstream` + `std::chrono::parse`
 *
 * 格式串两侧都是**运行时值**（我方接受 `std::string_view fmt`，标准库侧的 `"{:...}"` 也在
 * 运行时拼接），所以对照的是「运行时格式串 + 固定数据」这一同形态问题，不是「编译期格式串
 * 被特化」的 `std::format`。`std::format`（编译期格式串）与 `std::get_time`（`std::tm` +
 * locale 的另一条历史路径）**不比**：前者与运行时 `string_view` 不是同一问题，后者不可比
 * （issue #659「不做的事」）。格式串取 `%H%M%S`（无字面量，ADR 0075 参考值的形态）与
 * `%H:%M:%S`（默认格式，带字面量）两个代表，**不覆盖全部 12 个格式符**——基准证明的是
 * 「同形态路径下的量级差」，不是逐格式符的性能清单。
 *
 * ## 口径（与仓内既有 perf 基准一致）
 *
 * - **batch**：每轮遍历一遍全部元素、整轮只读一对时钟；轮内操作数均摊后取中位数 =
 *   issue/ADR 参考值所用的「10 万元素 × 50 轮中位数」。这是主水平值，报告里同时给
 *   mean / p50 / p99（p99 是**轮均值**的 p99）。
 * - **per-element**：每个元素单独读一对时钟，扣减空区间开销后给出真实 p50/p99
 *   （逐元素计时必然扰动管线，net 是偏保守的上界；与 `bar_perf_bench` 的逐笔 pass 同口径）。
 * - 只报告数值、**无阈值断言**（`docs/unit-test-standard.md` 判据 4.3），`perf` 标签 +
 *   `RUN_SERIAL`，不进默认 fast 门禁。计时复用 `bench_support.h` 的 RDTSC 设施
 *   （仓内唯一一份计时实现，不另写一套）。
 *
 * ## 路径身份自检
 *
 * 计时前对**全部元素**逐条比对三方：我方输出、标准库输出、以及用 `snprintf` 独立推导的
 * 期望文本（解析侧比对回读的秒值）。三者一致才说明两条计时路径处理的是同一批输入、做的
 * 是同一件事——不是空循环，也不是两边工作量不同的错位对照（格式串不同、输出长度不同都会
 * 在这里失败）。计时循环内的 sink 由输出自身派生，收尾时与自检算出的期望累计值比对，
 * 防止编译器把整段计时循环判成死代码；每个场景的期望指纹随报告打印，跨机器/跨 commit
 * 可判断「两次运行是否真的跑了同一份工作」。
 *
 * ## 工具链矩阵（标准库解析半边）
 *
 * `std::chrono::parse` 是 C++20 `<chrono>` 的解析设施：libstdc++ 到 **GCC 14** 才实现
 * （GCC 13 的 `bits/chrono_io.h` 里 `from_stream` 还是 `TODO`，只有格式化）。本仓 Linux
 * 侧钉 GCC 13、Windows 侧是 MSVC（后者提供该 API），故标准库解析半边由 CMake 探测
 * （`check_cxx_source_compiles` → `DZ_HAS_CHRONO_PARSE`）条件编译：不支持时基准照常构建、
 * 照常测量我方解析成本，并打印明确的 unsupported 行；**不静默换成 `std::get_time`**
 * （`std::tm` + locale 的另一条路径，与 `string_view` 解析不可比，issue #659 明确排除）。
 * 格式化半边（`std::vformat`）在 GCC 13 起即完整可用，不受此限。
 *
 * ## 测量边界
 *
 * 标准库解析只能从流解析（`std::chrono::parse` 的 API 形态），故每次调用新建一个
 * `std::istringstream`，这个成本计入标准库侧——它是「用这个 API 解析一段文本」的真实成本。
 * 我方解析是 `string_view` 上的单函数调用，不含任何流对象。两者的差异在报告里如实呈现。
 *
 * ## 运行
 *
 * ```bash
 * ./scripts/build.sh
 * ./scripts/test.sh --label perf
 * ctest --preset linux-release-perf -V -R bench_time_format_parse
 * ./build/linux/x86_64/Release/tests/bench_time_format_parse
 * ./build/linux/x86_64/Release/tests/bench_time_format_parse --quick
 * ```
 *
 * 本基准只碰 header-only 的 `Time`，不读 `DZTRADER_HOME`（与 `bench_series_read` 同类）。
 * 结果记录方式见 docs/agents/build-appendix.md「性能基准」。
 */
#include <dztrader/date_time/time.h>

#include "bench_support.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <format>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

// 工具链是否有 C++20 <chrono> 解析（libstdc++ >= 14 / MSVC）。由 CMake 的
// check_cxx_source_compiles 探测后定义；缺失说明有人绕过 CMake 直接编译本文件。
#ifndef DZ_HAS_CHRONO_PARSE
#error "DZ_HAS_CHRONO_PARSE must be defined by cmake (check_cxx_source_compiles)"
#endif

namespace {

using dztrader::Time;
using dztrader::strategy_api::bench_support::Clock;
using dztrader::strategy_api::bench_support::compiler_name;
using dztrader::strategy_api::bench_support::Fingerprint;
using dztrader::strategy_api::bench_support::make_clock;
using dztrader::strategy_api::bench_support::print_bench_header;
using dztrader::strategy_api::bench_support::quick_mode;
using dztrader::strategy_api::bench_support::report_self_check_failure;
using dztrader::strategy_api::bench_support::Statistics;
using dztrader::strategy_api::bench_support::subtract_overhead;
using dztrader::strategy_api::bench_support::summarize;
using dztrader::strategy_api::bench_support::tsc_now;

/// 基准名（自检与诊断统一用）
constexpr const char* kBench = "bench_time_format_parse";

// ============================================================
// 基准参数
// ============================================================

/// 每个场景的元素数（issue #659 参考口径：10 万元素）
constexpr std::size_t kElements = 100'000;
/// 批式 pass 的轮数（参考口径：50 轮）
constexpr std::size_t kBatchRounds = 50;
/// `--quick` 的元素数与轮数（秒级自测，只证明基准还能跑通，数值不作对比）
constexpr std::size_t kQuickElements = 2'000;
constexpr std::size_t kQuickBatchRounds = 5;
/// 逐元素 pass 之前的预热遍历次数（分支预测与缓存进入稳态，结果丢弃）
constexpr std::size_t kWarmUpPasses = 2;
/// 秒/天：`Time` 的定义域（0..86399）
constexpr std::uint64_t kSecondsPerDay = 86'400;
/// 元素生成步长：与 86400 互质的质数 → 前 86400 个元素恰好铺满定义域，时分秒的补零/进位
/// 分支（例如 00、09、59）全部被覆盖，不是只量了一种幸运输入。
constexpr std::uint64_t kElementStride = 7'919;

// ============================================================
// 场景
// ============================================================

/// 被测操作类别
enum class Kind {
    Format,  ///< 文本化：Time -> text
    Parse,   ///< 解析：text -> Time
};

/// 一个对照场景：同一格式串下「我们」与「标准库」两侧
struct Scenario {
    Kind kind = Kind::Format;  ///< 操作类别
    const char* name = "";     ///< 报告名（仅显示用，不作判据）
    std::string format;        ///< 运行时格式串（两侧共用）
    char separator = '\0';     ///< 期望文本的分隔符（'\0' = 无）；独立推导期望文本用
                               ///  与 format 的冗余是有意的：oracle 不解析格式串，避免
                               ///  「用被测实现推导期望值」的循环论证
};

/// 场景清单：两个代表性格式串 × 两类操作。`%H%M%S` 是 ADR 0075 参考值用的无分隔符形态，
/// `%H:%M:%S` 是 `Time` 的默认格式（带字面量）。
std::vector<Scenario> make_scenarios() {
    return {
        Scenario{Kind::Format, "format %H%M%S", "%H%M%S", '\0'},
        Scenario{Kind::Format, "format %H:%M:%S", "%H:%M:%S", ':'},
        Scenario{Kind::Parse, "parse %H%M%S", "%H%M%S", '\0'},
        Scenario{Kind::Parse, "parse %H:%M:%S", "%H:%M:%S", ':'},
    };
}

// ============================================================
// 输入与独立推导的期望值
// ============================================================

/**
 * @brief 确定性生成铺满 `Time` 定义域的元素
 * @param count 元素数
 * @return 元素序列
 */
std::vector<Time> make_times(std::size_t count) {
    std::vector<Time> times;
    times.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        const std::uint64_t secs =
            (static_cast<std::uint64_t>(i) * kElementStride) % kSecondsPerDay;
        times.push_back(Time{static_cast<std::int32_t>(secs)});
    }
    return times;
}

/**
 * @brief 独立推导的期望文本：只用 `snprintf`，不经我方 formatter、也不经标准库格式化
 * @param t 时间
 * @param separator 分隔符（'\0' = 无分隔符）
 * @return 期望文本
 */
std::string expected_text(const Time& t, char separator) {
    char buffer[32] = {};
    if (separator == '\0') {
        static_cast<void>(std::snprintf(buffer, sizeof(buffer), "%02d%02d%02d", t.hour(),
                                        t.minute(), t.second()));
    } else {
        static_cast<void>(std::snprintf(buffer, sizeof(buffer), "%02d%c%02d%c%02d", t.hour(),
                                        separator, t.minute(), separator, t.second()));
    }
    return std::string(buffer);
}

/// 一个场景在计时前的准备结果（独立推导 + 路径身份证据）
struct Verified {
    std::vector<std::string> texts;   ///< 每元素的期望文本（解析场景即输入）
    std::uint64_t expected_sink = 0;  ///< 单次遍历的期望累计值（sink 自检的右值）
    std::uint64_t fingerprint = 0;    ///< 全部期望值的 FNV-1a 指纹（可复现校验）
};

/**
 * @brief 计时前的准备：独立推导每元素期望文本、期望累计值与指纹
 * @param scenario 被测场景
 * @param times 元素序列
 * @return 准备结果
 */
Verified prepare(const Scenario& scenario, const std::vector<Time>& times) {
    Verified verified;
    verified.texts.reserve(times.size());
    Fingerprint fingerprint;
    for (const Time& t : times) {
        verified.texts.push_back(expected_text(t, scenario.separator));
        // 格式化侧的 sink 是输出长度，解析侧的 sink 是回读的秒值
        const std::uint64_t value = scenario.kind == Kind::Format
                                        ? static_cast<std::uint64_t>(verified.texts.back().size())
                                        : static_cast<std::uint64_t>(t.seconds_since_midnight());
        verified.expected_sink += value;
        fingerprint.mix(value);
    }
    verified.fingerprint = fingerprint.value();
    return verified;
}

// ============================================================
// 路径身份自检（计时前，全部元素）
// ============================================================

/**
 * @brief 校验我方路径：格式化比文本、解析比回读秒值；不一致即报告并失败
 * @param scenario 被测场景
 * @param times 元素序列
 * @param texts 独立推导的期望文本
 * @return true = 全部一致
 */
bool verify_ours(const Scenario& scenario,
                 const std::vector<Time>& times,
                 const std::vector<std::string>& texts) {
    for (std::size_t i = 0; i < times.size(); ++i) {
        if (scenario.kind == Kind::Format) {
            const std::string actual = times[i].to_string(scenario.format);
            if (actual != texts[i]) {
                report_self_check_failure(kBench, "check=ours_format_output");
                std::fprintf(stderr, "detail | scenario=%s index=%zu actual=%s expected=%s\n",
                             scenario.name, i, actual.c_str(), texts[i].c_str());
                return false;
            }
        } else {
            const std::int32_t actual =
                Time::from_string(texts[i], scenario.format).seconds_since_midnight();
            if (actual != times[i].seconds_since_midnight()) {
                report_self_check_failure(kBench, "check=ours_parse_value");
                std::fprintf(stderr, "detail | scenario=%s index=%zu actual=%d expected=%d\n",
                             scenario.name, i, actual, times[i].seconds_since_midnight());
                return false;
            }
        }
    }
    return true;
}

#if DZ_HAS_CHRONO_PARSE
/**
 * @brief 标准库解析路径：新建流 + `std::chrono::parse`，返回回读的秒值
 *
 * 只从流解析是该 API 的形态，每次调用的流构造成本计入标准库侧（见文件头「测量边界」）。
 *
 * @param text 待解析文本
 * @param format 运行时格式串
 * @return 解析出的距午夜秒数（失败时为流状态错，调用方已在自检阶段排除）
 */
std::int64_t stdlib_parse_seconds(const std::string& text, const std::string& format) {
    std::istringstream stream{text};
    std::chrono::seconds parsed{};
    stream >> std::chrono::parse(format.c_str(), parsed);
    return parsed.count();
}
#endif

/**
 * @brief 校验标准库路径：格式化恒可校验；解析半边仅在工具链实现 `std::chrono::parse` 时校验
 * @param scenario 被测场景
 * @param times 元素序列
 * @param texts 独立推导的期望文本
 * @return true = 一致（或该工具链上不存在这条路径）
 */
bool verify_stdlib(const Scenario& scenario,
                   const std::vector<Time>& times,
                   const std::vector<std::string>& texts) {
    if (scenario.kind == Kind::Format) {
        // 运行时拼接 "{:...}"：让格式串对编译器不透明，与本方 string_view fmt 同形态
        const std::string vformat_string = "{:" + scenario.format + "}";
        for (std::size_t i = 0; i < times.size(); ++i) {
            std::chrono::seconds duration{times[i].seconds_since_midnight()};
            const std::string actual =
                std::vformat(vformat_string, std::make_format_args(duration));
            if (actual != texts[i]) {
                report_self_check_failure(kBench, "check=std_format_output");
                std::fprintf(stderr, "detail | scenario=%s index=%zu actual=%s expected=%s\n",
                             scenario.name, i, actual.c_str(), texts[i].c_str());
                return false;
            }
        }
        return true;
    }
#if DZ_HAS_CHRONO_PARSE
    for (std::size_t i = 0; i < times.size(); ++i) {
        const std::int64_t actual = stdlib_parse_seconds(texts[i], scenario.format);
        if (actual != static_cast<std::int64_t>(times[i].seconds_since_midnight())) {
            report_self_check_failure(kBench, "check=std_parse_value");
            std::fprintf(stderr, "detail | scenario=%s index=%zu actual=%lld expected=%d\n",
                         scenario.name, i, static_cast<long long>(actual),
                         times[i].seconds_since_midnight());
            return false;
        }
    }
#endif
    return true;
}

// ============================================================
// 计时
// ============================================================

/// 计时循环的输出汇聚：既防死代码消除，也是路径身份证据（须等于期望累计值）
struct Sink {
    std::uint64_t batch = 0;        ///< 批式 pass 累计值（期望 = rounds × expected_sink）
    std::uint64_t per_element = 0;  ///< 逐元素 pass 累计值（期望 = expected_sink）
    std::uint64_t warm_up = 0;      ///< 预热遍历累计值（只为让预热不被优化掉）
};

/**
 * @brief 批式计时：每轮遍历全部元素、整轮只读一对时钟
 * @param op 单元素操作（返回输出派生的无符号值）
 * @param elements 元素数
 * @param rounds 轮数
 * @param sink 输出累计
 * @return 每轮周期数
 */
template <typename Op>
std::vector<std::uint64_t> run_batch(const Op& op,
                                     std::size_t elements,
                                     std::size_t rounds,
                                     Sink& sink) {
    std::vector<std::uint64_t> cycles;
    cycles.reserve(rounds);
    for (std::size_t round = 0; round < rounds; ++round) {
        const std::uint64_t begin = tsc_now();
        for (std::size_t i = 0; i < elements; ++i) {
            sink.batch += op(i);
        }
        cycles.push_back(tsc_now() - begin);
    }
    return cycles;
}

/**
 * @brief 逐元素计时：每个元素单独读一对时钟（先跑若干次预热遍历，不计时也不计入 sink）
 * @param op 单元素操作
 * @param elements 元素数
 * @param sink 输出累计
 * @return 每元素周期数
 */
template <typename Op>
std::vector<std::uint64_t> run_per_element(const Op& op, std::size_t elements, Sink& sink) {
    for (std::size_t pass = 0; pass < kWarmUpPasses; ++pass) {
        for (std::size_t i = 0; i < elements; ++i) {
            sink.warm_up += op(i);
        }
    }
    std::vector<std::uint64_t> cycles;
    cycles.reserve(elements);
    for (std::size_t i = 0; i < elements; ++i) {
        const std::uint64_t begin = tsc_now();
        sink.per_element += op(i);
        cycles.push_back(tsc_now() - begin);
    }
    return cycles;
}

/**
 * @brief 轮级周期数 → 单操作 ns（把每轮均值除以轮内操作数）
 *
 * 返回的 `count` 是轮数，`mean/p50/p99/max` 已摊到单操作。**`p99` 只在轮数足够时才有意义**：
 * 50 轮下 `summarize` 的 0.99 分位索引落在第 49 个样本 = 最大值，故本基准把 batch 层的尾部
 * 指标按 `max`（最差一轮）报告，不把它叫 p99（p99 由逐元素 pass 提供）。
 *
 * @param cycles 每轮周期数
 * @param elements 轮内操作数
 * @param ns_per_cycle 每周期纳秒数
 * @return 单操作分布（轮均值分布）
 */
Statistics batch_level(const std::vector<std::uint64_t>& cycles,
                       std::size_t elements,
                       double ns_per_cycle) {
    Statistics stats = summarize(cycles, ns_per_cycle);
    const auto scale = static_cast<double>(elements);
    stats.mean /= scale;
    stats.p50 /= scale;
    stats.p99 /= scale;
    stats.max /= scale;
    return stats;
}

/**
 * @brief 逐元素周期数 → 扣减空区间开销后的单操作 ns
 * @param cycles 每元素周期数
 * @param overhead 空区间成对读时钟开销
 * @param ns_per_cycle 每周期纳秒数
 * @return 单操作分布（net，`count` = 样本数）
 */
Statistics per_element_level(const std::vector<std::uint64_t>& cycles,
                             const Statistics& overhead,
                             double ns_per_cycle) {
    return subtract_overhead(summarize(cycles, ns_per_cycle), overhead);
}

/// 一次运行的固定参数
struct RunConfig {
    std::size_t elements = 0;  ///< 每场景元素数
    std::size_t rounds = 0;    ///< 批式轮数
    Clock clock;               ///< 计时环境（TSC 标定 + 空区间开销）
};

/// 一侧（我们 / 标准库）的测量结果
struct SideValues {
    bool available = false;              ///< 该工具链上这条路径是否存在
    Statistics batch;                    ///< 批式：轮均值分布（主水平值；见 batch_level）
    Statistics per_element;              ///< 逐元素：net 分布（p50/p99 的来源）
    std::uint64_t batch_sink = 0;        ///< 批式 pass 累计值
    std::uint64_t per_element_sink = 0;  ///< 逐元素 pass 累计值
    std::uint64_t warm_up_sink = 0;      ///< 预热遍历累计值
};

/**
 * @brief 跑一侧的批式 + 逐元素两趟计时
 * @param op 单元素操作
 * @param config 运行参数
 * @return 该侧数值（`available` 恒为 true；不可用的路径在调用方不调用本函数）
 */
template <typename Op>
SideValues measure(const Op& op, const RunConfig& config) {
    SideValues values;
    values.available = true;
    Sink sink;
    const std::vector<std::uint64_t> batch_cycles =
        run_batch(op, config.elements, config.rounds, sink);
    values.batch = batch_level(batch_cycles, config.elements, config.clock.ns_per_cycle);
    values.batch_sink = sink.batch;
    const std::vector<std::uint64_t> element_cycles = run_per_element(op, config.elements, sink);
    values.per_element =
        per_element_level(element_cycles, config.clock.overhead, config.clock.ns_per_cycle);
    values.per_element_sink = sink.per_element;
    values.warm_up_sink = sink.warm_up;
    return values;
}

/// @brief 我方格式化路径
SideValues measure_ours_format(const std::string& format,
                               const std::vector<Time>& times,
                               const RunConfig& config) {
    return measure(
        [&](std::size_t i) -> std::uint64_t { return times[i].to_string(format).size(); }, config);
}

/// @brief 我方解析路径
SideValues measure_ours_parse(const std::string& format,
                              const std::vector<std::string>& texts,
                              const RunConfig& config) {
    return measure(
        [&](std::size_t i) -> std::uint64_t {
            return static_cast<std::uint64_t>(
                Time::from_string(texts[i], format).seconds_since_midnight());
        },
        config);
}

/// @brief 标准库格式化路径（`std::vformat`，运行时格式串）
SideValues measure_stdlib_format(const std::string& format,
                                 const std::vector<Time>& times,
                                 const RunConfig& config) {
    const std::string vformat_string = "{:" + format + "}";
    return measure(
        [&](std::size_t i) -> std::uint64_t {
            std::chrono::seconds duration{times[i].seconds_since_midnight()};
            return std::vformat(vformat_string, std::make_format_args(duration)).size();
        },
        config);
}

#if DZ_HAS_CHRONO_PARSE
/// @brief 标准库解析路径（新建流 + `std::chrono::parse`）
SideValues measure_stdlib_parse(const std::string& format,
                                const std::vector<std::string>& texts,
                                const RunConfig& config) {
    return measure(
        [&](std::size_t i) -> std::uint64_t {
            return static_cast<std::uint64_t>(stdlib_parse_seconds(texts[i], format));
        },
        config);
}
#endif

/**
 * @brief 自检 sink：两侧计时区间必须处理完全部元素并产出与独立推导一致的累计值
 *
 * 三趟各自的期望值不同：批式 pass 遍历 `rounds` 轮，逐元素 pass 遍历一遍，预热 pass 遍历
 * `kWarmUpPasses` 遍。三者都对上，才说明计时循环真的跑了全部元素、没被编译器判成死代码，
 * 也说明预热确实执行过（预热被优化掉不会影响数值正确性，但会让 p50/p99 失去稳态前提）。
 *
 * @param scenario 被测场景
 * @param side_name 侧名（`ours` / `std`）
 * @param values 该侧测量结果
 * @param verified 独立推导结果
 * @param config 运行参数
 * @return true = 三趟累计值都符合期望
 */
bool check_sink(const Scenario& scenario,
                const char* side_name,
                const SideValues& values,
                const Verified& verified,
                const RunConfig& config) {
    const std::uint64_t expected_batch =
        verified.expected_sink * static_cast<std::uint64_t>(config.rounds);
    const std::uint64_t expected_warm_up =
        verified.expected_sink * static_cast<std::uint64_t>(kWarmUpPasses);
    if (values.batch_sink != expected_batch || values.per_element_sink != verified.expected_sink ||
        values.warm_up_sink != expected_warm_up) {
        report_self_check_failure(kBench, "check=sink");
        std::fprintf(stderr,
                     "detail | scenario=%s path=%s batch_sink=%llu expected=%llu "
                     "element_sink=%llu expected=%llu warm_up_sink=%llu expected=%llu\n",
                     scenario.name, side_name, static_cast<unsigned long long>(values.batch_sink),
                     static_cast<unsigned long long>(expected_batch),
                     static_cast<unsigned long long>(values.per_element_sink),
                     static_cast<unsigned long long>(verified.expected_sink),
                     static_cast<unsigned long long>(values.warm_up_sink),
                     static_cast<unsigned long long>(expected_warm_up));
        return false;
    }
    return true;
}

// ============================================================
// 驱动与报告
// ============================================================

/// 一个场景的完整结果
struct ScenarioResult {
    Scenario scenario;  ///< 场景（含运行时格式串）
    Verified verified;  ///< 独立推导结果（期望文本/累计值/指纹）
    SideValues ours;    ///< 我方数值
    SideValues stdlib;  ///< 标准库数值（`available == false` 表示该工具链没有这条路径）
};

/**
 * @brief 跑一个场景：准备 → 路径身份自检 → 两侧测量 → sink 自检
 * @param scenario 被测场景
 * @param times 元素序列
 * @param config 运行参数
 * @param result 输出结果
 * @return true = 全部通过
 */
bool run_scenario(const Scenario& scenario,
                  const std::vector<Time>& times,
                  const RunConfig& config,
                  ScenarioResult& result) {
    result.scenario = scenario;
    result.verified = prepare(scenario, times);
    if (!verify_ours(scenario, times, result.verified.texts) ||
        !verify_stdlib(scenario, times, result.verified.texts)) {
        return false;
    }

    result.ours = scenario.kind == Kind::Format
                      ? measure_ours_format(scenario.format, times, config)
                      : measure_ours_parse(scenario.format, result.verified.texts, config);
    if (!check_sink(scenario, "ours", result.ours, result.verified, config)) {
        return false;
    }

    if (scenario.kind == Kind::Format) {
        // 格式化半边在 GCC 13 起即完整可用（std::vformat + chrono formatter）
        result.stdlib = measure_stdlib_format(scenario.format, times, config);
    } else {
#if DZ_HAS_CHRONO_PARSE
        result.stdlib = measure_stdlib_parse(scenario.format, result.verified.texts, config);
#else
        result.stdlib.available = false;
        return true;
#endif
    }
    return check_sink(scenario, "std", result.stdlib, result.verified, config);
}

/// @brief 打印「场景 × 侧」的原始数值表
void print_values(const std::vector<ScenarioResult>& results) {
    std::printf(
        "per-operation ns | batch = one clock pair per round, mean over the round divided by its "
        "ops; per_element = net of empty-region timer overhead\n");
    std::printf("%-20s %-6s %10s %10s %10s %10s %10s\n", "scenario", "side", "batch_mean",
                "batch_p50", "batch_max", "elem_p50", "elem_p99");
    const auto print_row = [](const char* name, const char* side, const Statistics& batch,
                              const Statistics& per_element) {
        std::printf("%-20s %-6s %10.2f %10.2f %10.2f %10.2f %10.2f\n", name, side, batch.mean,
                    batch.p50, batch.max, per_element.p50, per_element.p99);
    };
    for (const ScenarioResult& result : results) {
        print_row(result.scenario.name, "ours", result.ours.batch, result.ours.per_element);
        if (result.stdlib.available) {
            print_row(result.scenario.name, "std", result.stdlib.batch, result.stdlib.per_element);
        } else {
            std::printf("%-20s %-6s %10s %10s %10s %10s %10s\n", result.scenario.name, "std", "n/a",
                        "n/a", "n/a", "n/a", "n/a");
        }
    }
    std::printf(
        "note | batch_max = worst round mean (with 50 rounds the 0.99 quantile indexes the max, "
        "so it is not a single-op p99); elem_p50/elem_p99 are cross-checks, their p99 tail is "
        "timer-overhead/scheduling sensitive\n");
}

/**
 * @brief 打印对照表（ns，倍数关系一眼可见）
 *
 * 两列统计量各有来源，不能互换：
 * - **p50 用 batch 层**：50 轮 × 10 万次的轮均值中位数，是 ADR 0075 参考值口径，也是本基准
 *   最稳的水平值（不受逐元素读时钟开销影响）。
 * - **p99 用逐元素层**：50 轮的轮均值凑不出有意义的 0.99 分位（索引落在最大值），故 p99
 *   只能来自逐元素 pass。这些操作只有 25–110 ns，逐元素 p99 会被计时开销尾部与调度噪声
 *   放大（实测同机连续跑 ±2 倍抖动），**倍数按量级读**，不要当精确值；batch 层的
 *   `batch_max`（最差一轮）在上一张表里给出，作为稳定的尾部交叉校验。
 *
 * @param results 全部场景结果
 */
void print_comparison(const std::vector<ScenarioResult>& results) {
    std::printf("\ncomparison | ratio = stdlib / ours, above 1 means ours is faster\n");
    std::printf(
        "p50 = batch median (stable, spec reference statistic); p99 = per-element net p99 "
        "(true tail, noise sensitive)\n");
    std::printf("%-20s %10s %10s %8s %10s %10s %8s\n", "scenario", "ours_p50", "std_p50", "ratio",
                "ours_p99", "std_p99", "ratio");
    for (const ScenarioResult& result : results) {
        if (!result.stdlib.available) {
            std::printf("%-20s %10.2f %10s %8s %10.2f %10s %8s\n", result.scenario.name,
                        result.ours.batch.p50, "n/a", "n/a", result.ours.per_element.p99, "n/a",
                        "n/a");
            continue;
        }
        std::printf("%-20s %10.2f %10.2f %8.2f %10.2f %10.2f %8.2f\n", result.scenario.name,
                    result.ours.batch.p50, result.stdlib.batch.p50,
                    result.stdlib.batch.p50 / result.ours.batch.p50, result.ours.per_element.p99,
                    result.stdlib.per_element.p99,
                    result.stdlib.per_element.p99 / result.ours.per_element.p99);
    }
}

/// @brief 打印批式中位数的 ns 与 TSC cycles（ADR 0075 参考值用的是 cycles 口径）
/// @param results 全部场景结果
/// @param tsc_ghz TSC 频率（GHz）
/// @param elements 本次运行的每场景元素数（报告头用，--quick 时与参考口径不同）
/// @param rounds 本次运行的批式轮数
void print_cycles(const std::vector<ScenarioResult>& results,
                  double tsc_ghz,
                  std::size_t elements,
                  std::size_t rounds) {
    std::printf(
        "\nbatch p50 in ns and tsc cycles | spec/ADR reference values use this statistic "
        "(100k elements x 50 rounds median; this run: %zu x %zu)\n",
        elements, rounds);
    std::printf("%-20s %10s %10s %10s %10s %8s\n", "scenario", "ours_ns", "ours_cyc", "std_ns",
                "std_cyc", "ratio");
    for (const ScenarioResult& result : results) {
        const double ours_ns = result.ours.batch.p50;
        const double ours_cyc = ours_ns * tsc_ghz;
        if (!result.stdlib.available) {
            std::printf("%-20s %10.2f %10.1f %10s %10s %8s\n", result.scenario.name, ours_ns,
                        ours_cyc, "n/a", "n/a", "n/a");
            continue;
        }
        const double std_ns = result.stdlib.batch.p50;
        const double std_cyc = std_ns * tsc_ghz;
        std::printf("%-20s %10.2f %10.1f %10.2f %10.1f %8.2f\n", result.scenario.name, ours_ns,
                    ours_cyc, std_ns, std_cyc, std_cyc / ours_cyc);
    }
}

/// @brief 打印路径身份证据与记录位置提示
void print_evidence(const std::vector<ScenarioResult>& results) {
    std::printf(
        "\nself-check | every element compared against independent snprintf derivation; "
        "timed sinks equal expected totals\n");
    for (const ScenarioResult& result : results) {
        std::printf("  %-20s fingerprint=%016llx expected_sink=%llu\n", result.scenario.name,
                    static_cast<unsigned long long>(result.verified.fingerprint),
                    static_cast<unsigned long long>(result.verified.expected_sink));
    }
#if !DZ_HAS_CHRONO_PARSE
    std::printf("\n");
    std::printf(
        "unsupported | path=std::chrono::parse reason=\"toolchain lacks c++20 chrono parsing "
        "(libstdc++ implements it in gcc 14; this build: %s)\" impact=\"stdlib parse comparison "
        "skipped, our parse cost still reported\"\n",
        compiler_name().c_str());
#endif
    std::printf(
        "\nrecord: docs/agents/build-appendix.md, section \"performance benchmarks\" "
        "(append machine + date + numbers to the baseline record)\n");
}

/**
 * @brief 跑整个基准
 * @param quick true = 小样本自测档
 * @return 进程退出码
 */
int run(bool quick) {
    const std::size_t elements = quick ? kQuickElements : kElements;
    const std::size_t rounds = quick ? kQuickBatchRounds : kBatchRounds;

    RunConfig config;
    config.elements = elements;
    config.rounds = rounds;
    config.clock = make_clock(kBench);
    const Clock& clock = config.clock;

    print_bench_header(
        "dztrader time format/parse benchmark (issue #659, ADR 0075)",
        "Time::to_string vs std::vformat | Time::from_string vs std::chrono::parse | "
        "same runtime format string",
        clock);
    std::printf(
        "workload | elements=%zu batch_rounds=%zu warm_up_passes=%zu formats=2 "
        "kinds=format,parse\n",
        elements, rounds, kWarmUpPasses);
    std::printf(
        "data | deterministic times covering 0..86399 seconds (stride=%llu coprime to "
        "86400)\n",
        static_cast<unsigned long long>(kElementStride));
#if DZ_HAS_CHRONO_PARSE
    std::printf("stdlib parse | std::chrono::parse available on this toolchain\n");
#else
    std::printf(
        "stdlib parse | std::chrono::parse NOT available on this toolchain "
        "(libstdc++ < 14), stdlib parse comparison will be skipped\n");
#endif
    if (quick) {
        std::printf("quick mode | reduced sample sizes (--quick)\n");
    }
    std::printf("\n");

    const std::vector<Time> times = make_times(elements);
    std::vector<ScenarioResult> results;
    const std::vector<Scenario> scenarios = make_scenarios();
    results.reserve(scenarios.size());
    for (const Scenario& scenario : scenarios) {
        ScenarioResult result;
        if (!run_scenario(scenario, times, config, result)) {
            return 1;
        }
        results.push_back(std::move(result));
    }

    print_values(results);
    print_comparison(results);
    print_cycles(results, clock.tsc_ghz, elements, rounds);
    print_evidence(results);
    return 0;
}

}  // namespace

int main(int argc, char** argv) { return run(quick_mode(argc, argv)); }
