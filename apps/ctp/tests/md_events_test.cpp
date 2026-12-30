#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <iterator>
#include <new>
#include <string>
#include <string_view>
#include <vector>

#include <magic_enum/magic_enum.hpp>

#include "md/md_events.h"

using namespace dztrader::ctp;

namespace {

// 本文件与 td_events_test.cpp 镜像保留一份释放计数原语与枚举覆盖校验助手:
// 每个测试目标是独立可执行文件, 替换全局 operator new/delete 的计数原语必须在各自 TU
// 定义 (不能共享头内联), 且 #1291/#1293 限定不新增测试夹具或共享测试头; 按
// unit-test-standard §5.2 有意重复, 两处改动需同步.

// 释放计数: 替换全局 operator new/delete, 精确统计 MdEvent::delete_data()
// 是否对每种类型恰好 delete 一次. 若 switch 漏 case 走未处理路径, 对象不会被释放,
// 仅凭 e.data == nullptr 的旧断言无法发现 (实现无条件置空).
std::atomic<bool> g_track_allocations{false};
std::atomic<int> g_live_allocations{0};
std::atomic<int> g_delete_calls{0};
std::atomic<void*> g_expected_free_pointer{nullptr};
std::atomic<bool> g_expected_free_seen{false};

/// 在统计窗口内分配并释放一个事件 data, 断言恰好释放一次.
template <typename Field>
void expect_freed_exactly_once(MdEventType type) {
    g_live_allocations.store(0, std::memory_order_relaxed);
    g_delete_calls.store(0, std::memory_order_relaxed);

    MdEvent e{};
    e.type = type;
    g_track_allocations.store(true, std::memory_order_relaxed);
    e.data = new Field{};
    e.delete_data();
    g_track_allocations.store(false, std::memory_order_relaxed);

    EXPECT_EQ(e.data, nullptr) << "type=" << static_cast<int>(type);
    EXPECT_EQ(g_live_allocations.load(std::memory_order_relaxed), 0)
        << "type=" << static_cast<int>(type) << " data not freed";
    EXPECT_EQ(g_delete_calls.load(std::memory_order_relaxed), 1)
        << "type=" << static_cast<int>(type) << " delete count";
}

/// 统计窗口内的分配/释放原语 (malloc/free 成对, 避免 -Wmismatched-new-delete).
void* tracked_alloc(std::size_t size) {
    void* p = std::malloc(size);
    if (p == nullptr) {
        throw std::bad_alloc{};
    }
    if (g_track_allocations.load(std::memory_order_relaxed)) {
        g_live_allocations.fetch_add(1, std::memory_order_relaxed);
    }
    return p;
}

void tracked_free(void* p) noexcept {
    if (p != nullptr && g_track_allocations.load(std::memory_order_relaxed)) {
        g_live_allocations.fetch_sub(1, std::memory_order_relaxed);
        g_delete_calls.fetch_add(1, std::memory_order_relaxed);
        if (p == g_expected_free_pointer.load(std::memory_order_relaxed)) {
            g_expected_free_seen.store(true, std::memory_order_relaxed);
        }
    }
    std::free(p);
}

template <typename Field>
void check_md_release(MdEventType type) {
    expect_freed_exactly_once<Field>(type);
}

struct MdReleaseCase {
    MdEventType type;
    void (*check)(MdEventType);
};

// 释放用例的唯一真相源: 每个可入队并被 MdEvent::delete_data 释放的 MdEventType 在此
// 登记对应 Field. MdDeleteEventDataAllMdTypes 逐项执行本表, MdEventTypeCoverage 用
// 本表名称与 magic_enum::enum_names 全集比对 — 新增枚举成员未归类即测试失败.
constexpr std::array<MdReleaseCase, 8> kMdReleaseCases{{
    {MdEventType::OnFrontConnected, &check_md_release<OnFrontConnectedField>},
    {MdEventType::OnFrontDisconnected, &check_md_release<OnFrontDisconnectedField>},
    {MdEventType::OnHeartbeatWarning, &check_md_release<OnHeartBeatWarningField>},
    {MdEventType::OnRspUserLogin, &check_md_release<OnRspUserLoginField>},
    {MdEventType::OnRspUserLogout, &check_md_release<OnRspUserLogoutField>},
    {MdEventType::OnRspError, &check_md_release<OnRspErrorField>},
    {MdEventType::OnRspSubMarketData, &check_md_release<OnRspSubMarketDataField>},
    {MdEventType::OnRspUnsubMarketData, &check_md_release<OnRspUnSubMarketDataField>},
}};

// 未纳入释放用例的 MdEventType:
// - Unknown: delete_data 无法确定构造类型, 只记日志不释放;
// - 预留值 (6/10/11/13) 与 OnRtnDepthMarketData (12, 不入队, SPI 线程直写 SHM).
constexpr std::array<MdEventType, 6> kMdExcludedTypes{
    MdEventType::Unknown,
    MdEventType::OnRspQueryMulticastInstrument,
    MdEventType::OnRspSubForQuoteSp,
    MdEventType::OnRspUnsubForQuoteSp,
    MdEventType::OnRtnDepthMarketData,
    MdEventType::OnRtnForQuoteResp,
};

std::string join_names(const std::vector<std::string_view>& names) {
    std::string joined;
    for (std::string_view name : names) {
        if (!joined.empty()) {
            joined += ", ";
        }
        joined += name;
    }
    return joined;
}

/// 枚举覆盖校验: 已测释放类型 + 显式未入队/预留类型必须恰好覆盖 enum_names 全集.
template <std::size_t N>
void expect_enum_fully_classified(std::string_view enum_label,
                                  const std::array<std::string_view, N>& all_names,
                                  const std::vector<std::string_view>& covered_names,
                                  const std::vector<std::string_view>& excluded_names) {
    std::vector<std::string_view> actual(all_names.begin(), all_names.end());
    std::vector<std::string_view> covered = covered_names;
    std::vector<std::string_view> excluded = excluded_names;
    std::sort(actual.begin(), actual.end());
    std::sort(covered.begin(), covered.end());
    std::sort(excluded.begin(), excluded.end());

    EXPECT_EQ(std::adjacent_find(covered.begin(), covered.end()), covered.end())
        << enum_label << ": duplicate covered members";
    EXPECT_EQ(std::adjacent_find(excluded.begin(), excluded.end()), excluded.end())
        << enum_label << ": duplicate excluded members";

    std::vector<std::string_view> overlap;
    std::set_intersection(covered.begin(), covered.end(), excluded.begin(), excluded.end(),
                          std::back_inserter(overlap));
    EXPECT_TRUE(overlap.empty()) << enum_label
                                 << ": both covered and excluded: " << join_names(overlap);

    std::vector<std::string_view> not_covered;
    std::set_difference(actual.begin(), actual.end(), covered.begin(), covered.end(),
                        std::back_inserter(not_covered));
    std::vector<std::string_view> unclassified;
    std::set_difference(not_covered.begin(), not_covered.end(), excluded.begin(), excluded.end(),
                        std::back_inserter(unclassified));
    EXPECT_TRUE(unclassified.empty())
        << enum_label << ": unclassified member(s): " << join_names(unclassified);

    std::vector<std::string_view> covered_unknown;
    std::set_difference(covered.begin(), covered.end(), actual.begin(), actual.end(),
                        std::back_inserter(covered_unknown));
    std::vector<std::string_view> excluded_unknown;
    std::set_difference(excluded.begin(), excluded.end(), actual.begin(), actual.end(),
                        std::back_inserter(excluded_unknown));
    std::vector<std::string_view> stale = covered_unknown;
    stale.insert(stale.end(), excluded_unknown.begin(), excluded_unknown.end());
    EXPECT_TRUE(stale.empty()) << enum_label << ": entries not in enum: " << join_names(stale);

    std::vector<std::string_view> classified;
    std::set_union(covered.begin(), covered.end(), excluded.begin(), excluded.end(),
                   std::back_inserter(classified));
    EXPECT_EQ(classified, actual) << enum_label << ": coverage mismatch";
}

}  // namespace

void* operator new(std::size_t size) { return tracked_alloc(size); }

void* operator new[](std::size_t size) { return tracked_alloc(size); }

void operator delete(void* p) noexcept { tracked_free(p); }

void operator delete[](void* p) noexcept { tracked_free(p); }

void operator delete(void* p, std::size_t) noexcept { tracked_free(p); }

void operator delete[](void* p, std::size_t) noexcept { tracked_free(p); }

// ============================================================================
// MD 事件释放测试
// ============================================================================

TEST(MdEventsTest, MdDeleteEventDataOnUnknown) {
    // Unknown 无法确定构造类型, delete_data 只置空 data, 不释放 payload.
    auto* payload = new OnFrontConnectedField{};
    MdEvent e{};
    e.type = MdEventType::Unknown;
    e.data = payload;
    g_expected_free_pointer.store(payload, std::memory_order_relaxed);
    g_expected_free_seen.store(false, std::memory_order_relaxed);
    g_track_allocations.store(true, std::memory_order_relaxed);
    e.delete_data();
    g_track_allocations.store(false, std::memory_order_relaxed);
    g_expected_free_pointer.store(nullptr, std::memory_order_relaxed);

    EXPECT_EQ(e.data, nullptr);
    EXPECT_FALSE(g_expected_free_seen.load(std::memory_order_relaxed))
        << "Unknown must not free data";
    delete payload;
}

TEST(MdEventsTest, MdDeleteEventDataOnInvalidValue) {
    // 99 不是 MdEventType 成员, 走 switch 之后的非法数值路径 (不释放、不崩溃、置空 data).
    auto* payload = new OnFrontConnectedField{};
    MdEvent e{};
    e.type = static_cast<MdEventType>(99);
    e.data = payload;
    g_expected_free_pointer.store(payload, std::memory_order_relaxed);
    g_expected_free_seen.store(false, std::memory_order_relaxed);
    g_track_allocations.store(true, std::memory_order_relaxed);
    e.delete_data();
    g_track_allocations.store(false, std::memory_order_relaxed);
    g_expected_free_pointer.store(nullptr, std::memory_order_relaxed);

    EXPECT_EQ(e.data, nullptr);
    EXPECT_FALSE(g_expected_free_seen.load(std::memory_order_relaxed))
        << "invalid value must not free data";
    delete payload;
}

// 所有可入队 MD 类型均恰好释放一次 (批量验证; 漏 case 会泄漏并在此失败)
TEST(MdEventsTest, MdDeleteEventDataAllMdTypes) {
    for (const auto& release_case : kMdReleaseCases) {
        release_case.check(release_case.type);
    }
}

// 枚举覆盖校验: 释放用例表 + 显式未入队/预留成员必须恰好覆盖 MdEventType 全集;
// 新增枚举成员未加入 kMdReleaseCases 或 kMdExcludedTypes 时此用例失败.
TEST(MdEventsTest, MdEventTypeCoverage) {
    std::vector<std::string_view> covered_names;
    covered_names.reserve(kMdReleaseCases.size());
    for (const auto& release_case : kMdReleaseCases) {
        const std::string_view name = magic_enum::enum_name(release_case.type);
        ASSERT_FALSE(name.empty()) << "type=" << static_cast<int>(release_case.type);
        covered_names.push_back(name);
    }
    std::vector<std::string_view> excluded_names;
    excluded_names.reserve(kMdExcludedTypes.size());
    for (MdEventType type : kMdExcludedTypes) {
        const std::string_view name = magic_enum::enum_name(type);
        ASSERT_FALSE(name.empty()) << "type=" << static_cast<int>(type);
        excluded_names.push_back(name);
    }
    expect_enum_fully_classified("MdEventType", magic_enum::enum_names<MdEventType>(),
                                 covered_names, excluded_names);
}
