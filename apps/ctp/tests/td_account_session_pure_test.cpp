#include "td/td_account_session_pure.h"

#include <chrono>
#include <format>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include <dztrader/date_time/date.h>

using namespace dztrader::ctp;

// ============================================================================
// OrderRefMap
// ============================================================================

TEST(OrderRefMapTest, EmptyReturnsNullptr) {
    OrderRefMap m;
    EXPECT_EQ(m.find_by_order_ref("1"), nullptr);
    EXPECT_EQ(m.size(), 0u);
}

TEST(OrderRefMapTest, InsertAndFindByOrderRef) {
    OrderRefMap m;
    m.insert_by_order_ref("1", 100);
    EXPECT_EQ(m.size(), 1u);
    const dztrader::OrderId* p = m.find_by_order_ref("1");
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(*p, 100);
}

TEST(OrderRefMapTest, MultipleEntries) {
    OrderRefMap m;
    m.insert_by_order_ref("1", 100);
    m.insert_by_order_ref("2", 200);
    m.insert_by_order_ref("3", 300);
    EXPECT_EQ(m.size(), 3u);
}

TEST(OrderRefMapTest, EraseByOrderRef) {
    OrderRefMap m;
    m.insert_by_order_ref("1", 100);
    m.erase_by_order_ref(OrderRefMap::unknown_session(), "1");
    EXPECT_EQ(m.find_by_order_ref("1"), nullptr);
    EXPECT_EQ(m.size(), 0u);
}

TEST(OrderRefMapTest, OverwriteByOrderRef) {
    OrderRefMap m;
    m.insert_by_order_ref("1", 100);
    m.insert_by_order_ref("1", 200);  // 覆盖
    EXPECT_EQ(*m.find_by_order_ref("1"), 200);
}

// C1: OrderRefMap 内部归一化到 12 位补零格式 (与 CTP 回传格式一致).
// place_order 用 std::to_string("1") insert, on_rtn_order 用 CTP 回传 "000000000001" find,
// 修复前两者格式不匹配导致本平台订单全被误判为外部订单.
TEST(OrderRefMapTest, NormalizeOrderRefInsertShortFindPadded) {
    OrderRefMap m;
    // place_order 用非补零格式登记
    m.insert_by_order_ref("1", 100);
    EXPECT_EQ(m.size(), 1u);
    // on_rtn_order 用 CTP 12 位补零格式查表, 应能找到
    const dztrader::OrderId* p = m.find_by_order_ref("000000000001");
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(*p, 100);
    // 反向也成立
    EXPECT_EQ(*m.find_by_order_ref("1"), 100);
}

TEST(OrderRefMapTest, NormalizeOrderRefInsertPaddedFindShort) {
    OrderRefMap m;
    // CTP 回传的外部订单回报用 12 位补零格式 insert
    m.insert_by_order_ref("000000000001", 200);
    // place_order 回滚用 std::to_string 格式 erase, 应能匹配
    EXPECT_EQ(*m.find_by_order_ref("1"), 200);
}

TEST(OrderRefMapTest, NormalizeOrderRefEraseByIdentity) {
    OrderRefMap m;
    m.insert_by_order_ref("1", 100);
    // erase 用补零格式, 应能删除非补零格式登记的条目
    m.erase_by_order_ref(OrderRefMap::unknown_session(), "000000000001");
    EXPECT_EQ(m.find_by_order_ref("1"), nullptr);
    EXPECT_EQ(m.find_by_order_ref("000000000001"), nullptr);
    EXPECT_EQ(m.size(), 0u);
}

TEST(OrderRefMapTest, NormalizeOrderRefLargeNumber) {
    OrderRefMap m;
    // 大数也归一化 (CTP OrderRef 最大 12 位 9)
    m.insert_by_order_ref("999999999999", 300);
    EXPECT_EQ(*m.find_by_order_ref("999999999999"), 300);
}

TEST(OrderRefMapTest, NonNumericOrderRefPassedThrough) {
    // 外部订单可能传入非数字 OrderRef: 原样返回, 不做补零归一化
    OrderRefMap m;
    m.insert_by_order_ref("EXT-1", 400);
    EXPECT_EQ(m.size(), 1u);
    const dztrader::OrderId* p = m.find_by_order_ref("EXT-1");
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(*p, 400);
    // 非数字串不会被当成数字补零后匹配
    EXPECT_EQ(m.find_by_order_ref("00000000EXT-1"), nullptr);
    m.erase_by_order_ref(OrderRefMap::unknown_session(), "EXT-1");
    EXPECT_EQ(m.find_by_order_ref("EXT-1"), nullptr);
    EXPECT_EQ(m.size(), 0u);
}

TEST(OrderRefMapTest, ThirteenDigitOrderRefNotTruncated) {
    // 超出 12 位但仍在 stoll 范围内: 原样保留, 不截断
    OrderRefMap m;
    const std::string ref = "1234567890123";
    m.insert_by_order_ref(ref, 500);
    const dztrader::OrderId* p = m.find_by_order_ref(ref);
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(*p, 500);
    EXPECT_EQ(m.size(), 1u);
}

TEST(OrderRefMapTest, OrderRefBeyondStollRangePassedThrough) {
    // 20 位数字超出 long long 范围: stoll 抛异常后原样返回
    OrderRefMap m;
    const std::string ref = "99999999999999999999";
    m.insert_by_order_ref(ref, 600);
    const dztrader::OrderId* p = m.find_by_order_ref(ref);
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(*p, 600);
    m.erase_by_order_ref(OrderRefMap::unknown_session(), ref);
    EXPECT_EQ(m.find_by_order_ref(ref), nullptr);
    EXPECT_EQ(m.size(), 0u);
}

TEST(OrderRefMapTest, Clear) {
    OrderRefMap m;
    m.insert_by_order_ref("1", 100);
    m.clear();
    EXPECT_EQ(m.size(), 0u);
    EXPECT_EQ(m.find_by_order_ref("1"), nullptr);
    EXPECT_EQ(m.find_strategy(100), nullptr);
}

// ============================================================================
// 会话键 (#810): CTP 的 OrderRef 唯一性作用域是 **(FrontID, SessionID)**
//
// 同一个 OrderRef 在两个会话里是**两笔不同委托**：`MaxOrderRef` 是按会话给的（openctp
// TTS 实测返回 "1"），同账户重登 / 两套栈并存都会复用号段，因此这不是理论风险。
// 只按 OrderRef 建键时 `unordered_map` 后写赢，两个会话被压成一条 —— 重放时新单被认成
// 旧 order_id 后被过滤器当重复重放 `kSkip` **吞掉**（#803 item26 实测 orders=9 只落 3 行），
// 或旧单被认成新 order_id 致 order_sys_id 错配（撤单会撤错单）。
// 本组用例的共同性质：**删掉会话维度后每一条断言都会变红**，不是「换个写法也过」。
// ============================================================================

TEST(OrderRefMapTest, SameOrderRefDifferentSessionsDoNotOverwrite) {
    // 核心 AC：两会话的同号登记必须各占一条，后写不得覆盖先写。
    OrderRefMap m;
    const OrderRefMap::SessionKey session_a{.front_id = 1, .session_id = 1234};
    const OrderRefMap::SessionKey session_b{.front_id = 1, .session_id = 5678};
    m.insert_by_order_ref(session_a, "1", 100);
    m.insert_by_order_ref(session_b, "1", 200);

    const dztrader::OrderId* from_a = m.find_by_order_ref(session_a, "1");
    ASSERT_NE(from_a, nullptr) << "session A's entry must survive session B's insert";
    EXPECT_EQ(*from_a, 100);
    const dztrader::OrderId* from_b = m.find_by_order_ref(session_b, "1");
    ASSERT_NE(from_b, nullptr) << "session B's entry must be reachable on its own";
    EXPECT_EQ(*from_b, 200)
        << "a single-key map returns 100 here: the second insert overwrote the first";
    // 按 (会话, OrderRef) 计：退化成单键时这里是 1，且上面两条断言必有一条红。
    EXPECT_EQ(m.size(), 2u);
}

TEST(OrderRefMapTest, ExactSessionBeatsSessionUnknownFallback) {
    // 解析顺序的唯一实现是 `resolve_by_order_ref`：**精确档先，会话未知档后**。
    // 会话未知档只为「登录日装载从历史行重建的旧单」存在（历史行没有会话坐标，#553）——
    // 顺序反过来，新会话的同号委托就会被装载出来的旧单抢走，正是 #810 要消的错。
    OrderRefMap m;
    const OrderRefMap::SessionKey exact{.front_id = 1, .session_id = 1234};
    m.insert_by_order_ref(exact, "2", 100);
    m.insert_by_order_ref("2", 999);  // 单参重载 = 两维皆 0 的会话未知档

    const dztrader::OrderId* hit = m.find_by_order_ref(exact, "2");
    ASSERT_NE(hit, nullptr);
    EXPECT_EQ(*hit, 100) << "the exact session entry must win over the unknown-session one";

    // 别的会话没有自己的条目 → 回落到未知档。这就是重启后 CTP 重放旧委托仍能命中原
    // order_id 的路径（#553 能力不得退化）。
    const dztrader::OrderId* fallback =
        m.find_by_order_ref(OrderRefMap::SessionKey{.front_id = 9, .session_id = 9999}, "2");
    ASSERT_NE(fallback, nullptr) << "an unrelated session must still reach the wildcard entry";
    EXPECT_EQ(*fallback, 999);

    // 无会话重载**只**查未知档（历史路径）：它看不到精确档的条目，否则「有没有会话坐标」
    // 这条区分就白设了。
    const dztrader::OrderId* by_ref_only = m.find_by_order_ref("2");
    ASSERT_NE(by_ref_only, nullptr);
    EXPECT_EQ(*by_ref_only, 999) << "the session-less overload must not see exact-session entries";
    // 精确档与未知档是两个键，互不覆盖 —— 单键实现下 size() 恒为 1。
    EXPECT_EQ(m.size(), 2u);
}

TEST(OrderRefMapTest, CrossSessionReplayHitsItsOwnOrderId) {
    // #803 item26 的真实数据形状（openctp TTS，账户 21825，两套隔离栈）：
    // - 会话 {1,1234}：order_ref 3/4/5 → order_id 1/2/3（柜台 OrderSysID 4114/4115/4116）；
    // - 重连后新会话 {1,5678}：号段复用 order_ref 3/4 → order_id 4/5（OrderSysID 4121/4124）。
    // 单值键下 ref 3 只留得下最后写入的 order_id 4，两会话的回放共用同一条映射：新单被认成
    // 旧 order_id 后被过滤器当重复 kSkip 吞掉 —— 实测「replay buffered orders=9」只落 3 行。
    OrderRefMap m;
    const OrderRefMap::SessionKey session_a{.front_id = 1, .session_id = 1234};
    const OrderRefMap::SessionKey session_b{.front_id = 1, .session_id = 5678};
    m.insert_by_order_ref(session_a, "3", 1);
    m.insert_by_order_ref(session_a, "4", 2);
    m.insert_by_order_ref(session_a, "5", 3);
    m.insert_by_order_ref(session_b, "3", 4);
    m.insert_by_order_ref(session_b, "4", 5);

    // 每个会话按**自己的**坐标查回自己的 order_id：这是回报识别的判据，错一条就是错配单。
    struct Case {
        OrderRefMap::SessionKey session;
        const char* ref;
        dztrader::OrderId want;
    };
    const Case cases[] = {
        {session_a, "000000000003", 1}, {session_a, "000000000004", 2},
        {session_a, "000000000005", 3}, {session_b, "000000000003", 4},
        {session_b, "000000000004", 5},
    };
    for (const Case& c : cases) {
        SCOPED_TRACE(
            std::format("session={}/{} ref={}", c.session.front_id, c.session.session_id, c.ref));
        const dztrader::OrderId* got = m.find_by_order_ref(c.session, c.ref);
        ASSERT_NE(got, nullptr) << "every session keeps its own ref " << c.ref;
        EXPECT_EQ(*got, c.want);
    }

    // 旧的全局键必须不复存在：无会话重载只查「会话未知」档，本用例一条也没往那一档写，
    // 因此同一个 ref 必须查不到 —— 「旧单被同号新单冒名」的通道已被关掉。
    EXPECT_EQ(m.find_by_order_ref("000000000003"), nullptr)
        << "the pre-#810 global (session-less) key must no longer resolve";
    EXPECT_EQ(m.find_by_order_ref("3"), nullptr)
        << "normalization must not reopen that path (short form = same key)";
    // 5 条 (会话, OrderRef) 对；单键实现下只剩 3 条。
    EXPECT_EQ(m.size(), 5u);

    // 歧义不猜：ref 3 在两个会话各有一个不同 order_id → 唯一性判据返回 nullptr。
    // 消费方（无会话字段的成交回报）据此回落 OrderSysID 索引，而不是随便挑一个。
    EXPECT_EQ(m.find_by_order_ref_unique("000000000003"), nullptr)
        << "two distinct order_ids for one ref is ambiguous, never pick one";
    // ref 5 只在会话 A 出现 → 唯一候选可以命中。
    const dztrader::OrderId* unique = m.find_by_order_ref_unique("000000000005");
    ASSERT_NE(unique, nullptr);
    EXPECT_EQ(*unique, 3);
}

TEST(OrderRefMapTest, EraseByOrderRefIsScopedToItsSession) {
    // 发单失败回滚语义（#810）：回滚与登记发生在**同一个 leg 的同一段代码**里，会话坐标此刻
    // 完全已知，所以只清本会话那一条。**不得**退化成「清全部会话」——
    // 新会话的 `order_ref_` 从 0 起号、`MaxOrderRef` 按会话给，新会话第一笔 leg 与上一会话
    // 撞同一个 ref 是常态（#803 的复现形态）。清全部会把上一会话那条合法条目一起删掉，随后
    // CTP 重放旧委托时精确档与未知档双双 miss → 判成外部单挂新 `order_id` —— 本票要消的错误
    // 从回滚路径重新长回来。
    OrderRefMap m;
    const OrderRefMap::SessionKey session_a{.front_id = 1, .session_id = 1234};
    const OrderRefMap::SessionKey session_b{.front_id = 1, .session_id = 5678};
    m.insert_by_order_ref(session_a, "7", 100);  // 上一会话的合法委托
    m.insert_by_order_ref(session_b, "7", 200);  // 本会话刚发出、发送失败的那一笔
    m.insert_by_order_ref(session_b, "8", 300);  // 相邻 ref，不得被连带删除
    ASSERT_EQ(m.size(), 3u);

    m.erase_by_order_ref(session_b, "7");

    EXPECT_EQ(m.size(), 2u) << "only the current session's entry for ref 7 may be removed";
    EXPECT_EQ(m.find_by_order_ref(session_b, "7"), nullptr)
        << "the failed leg's own registration must be gone";
    const dztrader::OrderId* peer = m.find_by_order_ref(session_a, "7");
    ASSERT_NE(peer, nullptr) << "the peer session's legitimate order must survive the rollback";
    EXPECT_EQ(*peer, 100);
    // 判据是「(会话, 归一化 order_ref) 相等」而不是前缀匹配：ref 8 必须原样留着。
    const dztrader::OrderId* other = m.find_by_order_ref(session_b, "8");
    ASSERT_NE(other, nullptr) << "erasing ref 7 must not touch ref 8";
    EXPECT_EQ(*other, 300);
}

// ============================================================================
// #810: 成交回报的会话无关定位（OrderSysID 索引 + 唯一性兜底）
//
// 为什么需要第二套判据：`CThostFtdcTradeField` **没有** `FrontID`/`SessionID` 字段，成交
// 回报无法用 `(会话, OrderRef)` 定位。若只靠 `OrderRef` 查「会话未知档」，本会话精确登记的
// 本地单就查不到（成交先于委托回报到达时、`OrderSysID` 索引也还没建起来），那笔成交会被
// 当成外部单挂到新 `order_id` 上。两条路各有判据边界：
// - `OrderSysID` 是交易所侧唯一编号，**与会话无关**，命中即无歧义；
// - 退到「该 ref 跨会话只对应唯一 order_id」时才用唯一性，**有歧义就不猜**。
// ============================================================================

TEST(OrderRefMapTest, OrderSysIdIndexLocatesAcrossSessions) {
    // 两会话复用同一 OrderRef，但 OrderSysID 各不同（柜台给的真实编号形态）。
    // 成交回报只能靠 OrderSysID 认回自己那一笔 —— 按 OrderRef 查会歧义（见下一个用例）。
    OrderRefMap m;
    m.insert_by_order_ref(OrderRefMap::SessionKey{.front_id = 1, .session_id = 1234},
                          "000000000003", 100);
    m.insert_by_order_ref(OrderRefMap::SessionKey{.front_id = 1, .session_id = 5678},
                          "000000000003", 200);
    m.insert_order_sys_id("    004114", 100);
    m.insert_order_sys_id("    004121", 200);

    const dztrader::OrderId* a = m.find_by_order_sys_id("    004114");
    ASSERT_NE(a, nullptr) << "session A's trade must resolve through its own counter id";
    EXPECT_EQ(*a, 100);
    const dztrader::OrderId* b = m.find_by_order_sys_id("    004121");
    ASSERT_NE(b, nullptr) << "session B's trade must resolve through its own counter id";
    EXPECT_EQ(*b, 200);
    // 空串不是身份：未回报的 leg 都空，登记进去会让所有 leg 抢同一个键。
    EXPECT_EQ(m.find_by_order_sys_id(""), nullptr);
    EXPECT_EQ(m.find_by_order_sys_id("    999999"), nullptr);
}

TEST(OrderRefMapTest, UniqueOrderRefFallbackRefusesWhenTwoSessionsDisagree) {
    // 成交侧的第二级兜底：`OrderSysID` 还没拿到时按 OrderRef 跨会话反查。
    // 判据是**唯一性**而不是「取第一个」——两会话各有一笔不同的委托时没有会话维度就分不开，
    // 猜一个会把成交挂到别人的父单上（比降级成外部单更糟：会污染真实委托的成交量 / 均价）。
    OrderRefMap m;
    m.insert_by_order_ref(OrderRefMap::SessionKey{.front_id = 1, .session_id = 1234},
                          "000000000003", 100);
    m.insert_by_order_ref(OrderRefMap::SessionKey{.front_id = 1, .session_id = 5678},
                          "000000000003", 200);
    EXPECT_EQ(m.find_by_order_ref_unique("000000000003"), nullptr)
        << "two distinct order_ids under one OrderRef is ambiguous: must not guess";
    // 两会话指向**同一个** order_id（同一笔委托被两会话看到）时无歧义，可以命中。
    // 用另一条 ref 表达，避免与上面「两会话各一笔」的条目混在一起（那才是歧义态）。
    OrderRefMap same_id;
    same_id.insert_by_order_ref(OrderRefMap::SessionKey{.front_id = 1, .session_id = 1234},
                                "000000000005", 300);
    same_id.insert_by_order_ref(OrderRefMap::SessionKey{.front_id = 1, .session_id = 5678},
                                "000000000005", 300);
    const dztrader::OrderId* same = same_id.find_by_order_ref_unique("000000000005");
    ASSERT_NE(same, nullptr) << "the same order_id under several sessions is not ambiguous";
    EXPECT_EQ(*same, 300);
    // 未登记 → nullptr（调用方据此落外部单路径）。
    EXPECT_EQ(m.find_by_order_ref_unique("000000000042"), nullptr);
}

// ============================================================================
// strategy_id 映射 (dztrader::OrderId -> 裸策略 ID, 回报回填用)
// ============================================================================

TEST(OrderRefMapTest, StrategyInsertAndFind) {
    OrderRefMap m;
    m.insert_strategy(100, "stg_a");
    const std::string* s = m.find_strategy(100);
    ASSERT_NE(s, nullptr);
    EXPECT_EQ(*s, "stg_a");
}

TEST(OrderRefMapTest, StrategyFindMissingReturnsNullptr) {
    OrderRefMap m;
    EXPECT_EQ(m.find_strategy(999), nullptr);
}

TEST(OrderRefMapTest, StrategyOverwrite) {
    OrderRefMap m;
    m.insert_strategy(100, "stg_a");
    m.insert_strategy(100, "stg_b");
    EXPECT_EQ(*m.find_strategy(100), "stg_b");
}

TEST(OrderRefMapTest, StrategyErase) {
    OrderRefMap m;
    m.insert_strategy(100, "stg_a");
    m.erase_strategy(100);
    EXPECT_EQ(m.find_strategy(100), nullptr);
}

TEST(OrderRefMapTest, StrategyEraseMissingNoOp) {
    OrderRefMap m;
    m.erase_strategy(999);
    EXPECT_EQ(m.find_strategy(999), nullptr);
}

// ============================================================================
// CancelContext (C4/#583: cancel_order 反向查找，**leg 粒度**)
//
// 两条定位方式（契约 td-order「撤单定位语义」）:
// - 方式 A: OrderSysID + ExchangeID（与会话无关, 重连 / 进程重启后仍有效）
// - 方式 B: FrontID + SessionID + OrderRef（回报未到时的兜底）
//
// 粒度是 leg：AUTO 拆单后一个父单对应 N 条柜台报单，每条有自己的 OrderRef。父单单槽
// 实现下 N 次登记只留得下最后一笔（撤单只能撤 1 个 leg）——本组钉「N 条各占一条、
// 互不覆盖」。
// ============================================================================

TEST(OrderRefMapTest, CancelContextEmptyReturnsNullptr) {
    OrderRefMap m;
    EXPECT_EQ(m.find_cancel_contexts(100), nullptr);
    EXPECT_EQ(m.find_cancel_context(100, "000000000001"), nullptr);
}

TEST(OrderRefMapTest, InsertAndFindCancelContext) {
    OrderRefMap m;
    // 下单时登记: 只有 order_ref / exchange / instrument + 当前会话三元组, 还没有 OrderSysID
    CancelContext ctx{.order_ref = "000000000001",
                      .exchange_id = "CFFEX",
                      .instrument_id = "IF2506",
                      .front_id = 5,
                      .session_id = 1234};
    m.insert_cancel_context(100, ctx);
    const std::vector<CancelContext>* all = m.find_cancel_contexts(100);
    ASSERT_NE(all, nullptr);
    ASSERT_EQ(all->size(), 1u);
    const CancelContext* p = m.find_cancel_context(100, "000000000001");
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(p->order_ref, "000000000001");
    EXPECT_TRUE(p->order_sys_id.empty()) << "no report yet, method A is not available";
    EXPECT_EQ(p->exchange_id, "CFFEX");
    EXPECT_EQ(p->instrument_id, "IF2506");
    EXPECT_EQ(p->front_id, 5);
    EXPECT_EQ(p->session_id, 1234);
    // leg 查找与 ref_to_id_ 同一归一化口径: 传短形态也能命中
    EXPECT_NE(m.find_cancel_context(100, "1"), nullptr);
}

TEST(OrderRefMapTest, MultiLegContextsDoNotOverwriteEachOther) {
    // #583 核心数据结构: AUTO 拆 3 leg 的三次登记必须各占一条（旧实现是父单单槽覆盖写）。
    OrderRefMap m;
    m.insert_cancel_context(100, CancelContext{.order_ref = "000000000001",
                                               .order_sys_id = "    900001",
                                               .exchange_id = "CFFEX",
                                               .instrument_id = "IF2506"});
    m.insert_cancel_context(100, CancelContext{.order_ref = "000000000002",
                                               .order_sys_id = "    900002",
                                               .exchange_id = "CFFEX",
                                               .instrument_id = "IF2506"});
    m.insert_cancel_context(100, CancelContext{.order_ref = "000000000003",
                                               .order_sys_id = "    900003",
                                               .exchange_id = "CFFEX",
                                               .instrument_id = "IF2506"});
    const std::vector<CancelContext>* all = m.find_cancel_contexts(100);
    ASSERT_NE(all, nullptr);
    ASSERT_EQ(all->size(), 3u) << "a parent order must be able to hold one context per leg";
    EXPECT_EQ((*all)[0].order_ref, "000000000001");
    EXPECT_EQ((*all)[1].order_ref, "000000000002");
    EXPECT_EQ((*all)[2].order_ref, "000000000003");
    for (int i = 1; i <= 3; ++i) {
        SCOPED_TRACE(i);
        const std::string ref = std::format("{:012}", i);
        const CancelContext* ctx = m.find_cancel_context(100, ref);
        ASSERT_NE(ctx, nullptr);
        EXPECT_EQ(ctx->order_sys_id, std::format("    90000{}", i));
    }
}

TEST(OrderRefMapTest, SameLegRefReRegistrationUpdatesInsteadOfAppending) {
    // 重连后重发同一 leg（同一 order_ref）: 只更新该 leg，不重复长出一条。
    OrderRefMap m;
    m.insert_cancel_context(
        100, CancelContext{
                 .order_ref = "000000000001", .exchange_id = "CFFEX", .instrument_id = "IF2506"});
    m.insert_cancel_context(
        100, CancelContext{
                 .order_ref = "000000000002", .exchange_id = "CFFEX", .instrument_id = "IF2506"});
    m.insert_cancel_context(100, CancelContext{.order_ref = "000000000002",
                                               .order_sys_id = "    900002",
                                               .exchange_id = "CFFEX",
                                               .instrument_id = "IF2506"});
    const std::vector<CancelContext>* all = m.find_cancel_contexts(100);
    ASSERT_NE(all, nullptr);
    ASSERT_EQ(all->size(), 2u);
    EXPECT_EQ((*all)[1].order_sys_id, "    900002");
}

TEST(OrderRefMapTest, UpdateCancelContextFillsOnlyMatchingLeg) {
    OrderRefMap m;
    for (int i = 1; i <= 3; ++i) {
        m.insert_cancel_context(100, CancelContext{.order_ref = std::format("{:012}", i),
                                                   .exchange_id = "CFFEX",
                                                   .instrument_id = "IF2506"});
    }
    // 模拟第 2 条 leg 的 CTP 回报: 定位字段按回报原样覆盖**该 leg**
    m.update_cancel_context(100, CancelContext{.order_ref = "000000000002",
                                               .order_sys_id = "    123456",
                                               .exchange_id = "CFFEX",
                                               .instrument_id = "IF2506",
                                               .front_id = 5,
                                               .session_id = 1234});
    const CancelContext* second = m.find_cancel_context(100, "000000000002");
    ASSERT_NE(second, nullptr);
    EXPECT_EQ(second->order_sys_id, "    123456")
        << "OrderSysID must be copied verbatim from the report";
    EXPECT_EQ(second->front_id, 5);
    EXPECT_EQ(second->session_id, 1234);
    // 其它 leg 的上下文不得被这条回报改写
    const CancelContext* first = m.find_cancel_context(100, "000000000001");
    ASSERT_NE(first, nullptr);
    EXPECT_TRUE(first->order_sys_id.empty());
    EXPECT_EQ(first->front_id, 0);
    const CancelContext* third = m.find_cancel_context(100, "000000000003");
    ASSERT_NE(third, nullptr);
    EXPECT_TRUE(third->order_sys_id.empty());
}

TEST(OrderRefMapTest, UpdateCancelContextEmptyFieldsIgnored) {
    OrderRefMap m;
    CancelContext ctx{.order_ref = "000000000001",
                      .order_sys_id = "123456",
                      .exchange_id = "CFFEX",
                      .instrument_id = "IF2506",
                      .front_id = 5,
                      .session_id = 1234};
    m.insert_cancel_context(100, ctx);
    // CTP 早期回报可能缺字段 (空串 / 0): 不得把已登记的有效值擦掉
    m.update_cancel_context(100, CancelContext{.order_ref = "000000000001"});
    const CancelContext* p = m.find_cancel_context(100, "000000000001");
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(p->order_ref, "000000000001");
    EXPECT_EQ(p->order_sys_id, "123456");
    EXPECT_EQ(p->exchange_id, "CFFEX");
    EXPECT_EQ(p->instrument_id, "IF2506");
    EXPECT_EQ(p->front_id, 5);
    EXPECT_EQ(p->session_id, 1234);
}

TEST(OrderRefMapTest, UpdateCancelContextMissingLegIgnored) {
    // 未 insert 的 leg（数据面不一致 / 该 leg 尚未登记）: update 应 no-op 且不凭空造出条目
    OrderRefMap m;
    m.insert_cancel_context(100, CancelContext{.order_ref = "000000000001"});
    m.update_cancel_context(100,
                            CancelContext{.order_ref = "000000000002", .order_sys_id = "123456"});
    EXPECT_EQ(m.find_cancel_context(100, "000000000002"), nullptr);
    ASSERT_NE(m.find_cancel_contexts(100), nullptr);
    EXPECT_EQ(m.find_cancel_contexts(100)->size(), 1u);
}

TEST(OrderRefMapTest, UpdateCancelContextNotFoundIgnored) {
    OrderRefMap m;
    // 未 insert 的 order_id（回报先于首条委托、或该父单未登记）, update 应 no-op 且不凭空造出条目
    CancelContext from_report{
        .order_ref = "000000000001", .order_sys_id = "123456", .front_id = 5, .session_id = 1234};
    m.update_cancel_context(999, from_report);
    EXPECT_EQ(m.find_cancel_contexts(999), nullptr);
}

TEST(OrderRefMapTest, ClearAlsoClearsCancelContext) {
    OrderRefMap m;
    m.insert_cancel_context(
        100, CancelContext{.order_ref = "000000000001", .front_id = 0, .session_id = 0});
    m.insert_cancel_context(
        100, CancelContext{.order_ref = "000000000002", .front_id = 0, .session_id = 0});
    m.clear();
    EXPECT_EQ(m.find_cancel_contexts(100), nullptr);
}

// ============================================================================
// 父单开平语义 (#580 / ADR 0069 Consequences)
//
// 策略侧看到的是父单：它的 `position_effect` 必须是用户传入的 AUTO，而不是这个 leg 的
// 真实开平。这张表只在 AUTO 时登记（显式标志两者相同，多存一份会产生「哪份是真相」）。
// ============================================================================

TEST(OrderRefMapTest, ParentEffectRoundTripsForAutoOnly) {
    OrderRefMap m;
    m.insert_parent_effect(100, dztrader::PositionEffect::Auto);
    const dztrader::PositionEffect* found = m.find_parent_effect(100);
    ASSERT_NE(found, nullptr) << "AUTO must be remembered as the parent effect";
    EXPECT_EQ(*found, dztrader::PositionEffect::Auto);

    // 显式标志不登记：查不到 = 消费方保留回报原值（两条路径都正确）。
    for (dztrader::PositionEffect explicit_effect :
         {dztrader::PositionEffect::Open, dztrader::PositionEffect::Close,
          dztrader::PositionEffect::CloseToday, dztrader::PositionEffect::CloseYesterday}) {
        SCOPED_TRACE(static_cast<int>(explicit_effect));
        m.insert_parent_effect(200, explicit_effect);
        EXPECT_EQ(m.find_parent_effect(200), nullptr)
            << "explicit offsets must not create a parent-effect entry";
    }
}

TEST(OrderRefMapTest, ParentEffectReRegistrationCanDowngradeToExplicit) {
    // 同一个 order_id 先当 AUTO 登记、后被显式标志覆盖：AUTO 条目必须被清掉，否则
    // 一条显式平仓回报会被错误地改写成 AUTO（真相表只剩一份，不能叠加）。
    OrderRefMap m;
    m.insert_parent_effect(300, dztrader::PositionEffect::Auto);
    ASSERT_NE(m.find_parent_effect(300), nullptr);
    m.insert_parent_effect(300, dztrader::PositionEffect::Close);
    EXPECT_EQ(m.find_parent_effect(300), nullptr)
        << "re-registering as an explicit offset must drop the AUTO entry";
}

TEST(OrderRefMapTest, ClearAlsoClearsParentEffect) {
    OrderRefMap m;
    m.insert_parent_effect(100, dztrader::PositionEffect::Auto);
    m.clear();
    EXPECT_EQ(m.find_parent_effect(100), nullptr);
}

// ============================================================================
// sync_order_ref (设计 §9.4)
// ============================================================================

TEST(SyncOrderRefTest, CtpMaxLarger) { EXPECT_EQ(sync_order_ref(5, 100), 101); }

TEST(SyncOrderRefTest, CurrentLarger) { EXPECT_EQ(sync_order_ref(200, 100), 201); }

TEST(SyncOrderRefTest, Equal) { EXPECT_EQ(sync_order_ref(100, 100), 101); }

TEST(SyncOrderRefTest, BothZero) { EXPECT_EQ(sync_order_ref(0, 0), 1); }

TEST(SyncOrderRefTest, NegativeCtpMax) { EXPECT_EQ(sync_order_ref(50, -1), 51); }

// ============================================================================
// parse_max_order_ref
// ============================================================================

TEST(ParseMaxOrderRefTest, ValidNumber) {
    EXPECT_EQ(parse_max_order_ref("100"), 100);
    EXPECT_EQ(parse_max_order_ref("0"), 0);
    EXPECT_EQ(parse_max_order_ref("999999"), 999999);
}

TEST(ParseMaxOrderRefTest, EmptyReturnsZero) {
    EXPECT_EQ(parse_max_order_ref(""), 0);
    EXPECT_EQ(parse_max_order_ref(nullptr), 0);
}

TEST(ParseMaxOrderRefTest, NonDigitReturnsZero) {
    EXPECT_EQ(parse_max_order_ref("abc"), 0);
    EXPECT_EQ(parse_max_order_ref("12abc"), 0);
}

// ============================================================================
// alert_report_due (持续异常告警的通知限频: 未知枚举 / 外部单重放告警共用)
// ============================================================================

TEST(AlertReportDueTest, NeverReportedIsDue) {
    // 0 / 负值 = 尚未上报过 -> 首次必发 (否则计数器涨了但界面永远收不到通知).
    EXPECT_TRUE(alert_report_due(1000, 0, 300));
    EXPECT_TRUE(alert_report_due(1000, -5, 300));
}

TEST(AlertReportDueTest, WithinIntervalIsThrottled) {
    // 间隔内只计数不通知: 未知枚举可能每条回报都带, 逐条通知会刷爆前端通知环.
    EXPECT_FALSE(alert_report_due(1299, 1000, 300));
    EXPECT_FALSE(alert_report_due(1000, 1000, 300));
}

TEST(AlertReportDueTest, AtOrBeyondIntervalIsDue) {
    EXPECT_TRUE(alert_report_due(1300, 1000, 300));
    EXPECT_TRUE(alert_report_due(2000, 1000, 300));
}

// ============================================================================
// replay_external_only_alarm (外部单「只在登录重放出现」告警, ADR 0049)
// ============================================================================

TEST(ReplayExternalOnlyAlarmTest, RecordNotAfterLastLiveReportIsAlarmed) {
    // 该记录的柜台时间早于最后一条实时回报 → 那时本会话已在收实时流, 按投资者级假设
    // 它本应实时到达并落库；仍以新记录出现在重放里 = 假设可能失效.
    const int64_t last_live = 100000;  // 交易日当天 10:00 前后 (值域只要求可比)
    EXPECT_TRUE(
        replay_external_only_alarm(/*in_replay=*/true, /*record_epoch_s=*/99000, last_live));
    EXPECT_TRUE(replay_external_only_alarm(true, last_live, last_live))
        << "同一秒内的记录同样应已到达 (同秒边界不豁免)";
}

TEST(ReplayExternalOnlyAlarmTest, RecordAfterLastLiveReportIsNotAlarmed) {
    // 晚于最后实时回报的记录无法判定: 可能是断线窗口内别的终端下的单, 只能靠重放补发.
    EXPECT_FALSE(replay_external_only_alarm(true, /*record_epoch_s=*/100001, 100000));
    EXPECT_FALSE(replay_external_only_alarm(true, 110000, 100000));
}

TEST(ReplayExternalOnlyAlarmTest, RealTimeRecordIsNeverAlarmed) {
    // 实时流记录不是本告警的取证对象 (判据只针对「只出现在重放里」).
    EXPECT_FALSE(replay_external_only_alarm(/*in_replay=*/false, 100000, 200000));
}

TEST(ReplayExternalOnlyAlarmTest, UnknownTimestampsAreNotAlarmed) {
    // 柜台时间未知 (InsertTime 解析失败) 或尚未观测到实时回报 (进程刚启动 / 跨日清空)
    // 时无从比较, 保守不告警.
    EXPECT_FALSE(replay_external_only_alarm(true, /*record_epoch_s=*/0, 100000));
    EXPECT_FALSE(replay_external_only_alarm(true, /*record_epoch_s=*/-1, 100000));
    EXPECT_FALSE(replay_external_only_alarm(true, 100000, /*last_live_epoch_s=*/0));
    EXPECT_FALSE(replay_external_only_alarm(true, 100000, /*last_live_epoch_s=*/-1));
}

// ============================================================================
// trading_day_usable (登录响应的会话交易日可用性)
// ============================================================================

TEST(TradingDayUsableTest, AcceptsRealTradingDay) {
    // 2026-07-27 距纪元天数 (与 mapping 测试同一常量口径).
    EXPECT_TRUE(trading_day_usable(dztrader::Date{2026, 7, 27}.days_since_epoch()));
    EXPECT_TRUE(trading_day_usable(1));
    EXPECT_TRUE(trading_day_usable(20000));
}

TEST(TradingDayUsableTest, RejectsParseFailureSentinel) {
    // TdSpi::OnRspUserLogin 在 parse_ctp_date 返回 dztrader::Date::INVALID.days_since_epoch()
    // 时保留的哨兵. 判为不可用 = 调用方按登录失败处置 (对齐 md 的 LoginParseError), 不进 LoggedIn.
    EXPECT_FALSE(trading_day_usable(std::numeric_limits<int32_t>::min()));
}

TEST(TradingDayUsableTest, RejectsEpochDayCollidingWithNa) {
    // 0 = dztrader::Date::INVALID.days_since_epoch(); "19700101" 解析结果与哨兵重合, 业务上不存在
    // 1970 年的真实交易日, 同样判为不可用 —— 否则登录会把整会话数据锚在纪元日.
    EXPECT_FALSE(trading_day_usable(0));
    EXPECT_FALSE(trading_day_usable(-1));
}

// ============================================================================
// login_failed_message (登录失败通知正文, #407)
// ============================================================================

TEST(LoginFailedMessageTest, IncludesReasonConsequenceAndRecovery) {
    // 登录失败停在 5/10「登录失败」(ADR 0059 决策 1), 界面已显示异常; 正文仍须给出
    // 「发生了什么」「会怎样」与下一步。#791 起恢复是默认路径: 排程在下一个登录时刻自动
    // 「先登出、再登录」, 不再要求用户手动登出重登 (#808)。
    //
    // 本文件是**纯函数**用例: 原因串由测试字面量直接传入, 不经过 CTP 文本编码转换链
    // (`to_utf8_from_gbk`), 所以整串 EXPECT_EQ 跨平台成立 (docs/unit-test-standard.md §3.8
    // 的整串禁则针对经过转换链的会话级消息; 会话级见 td_position_lifecycle_test 的
    // 平台无关前缀断言)。
    const std::string msg = login_failed_message(TdFailureCode::LoginParseError,
                                                 "交易日无效（原始值 \"00000000\"）", false);
    EXPECT_EQ(msg,
              "交易登录失败（交易日无效（原始值 \"00000000\"）），本次登录不再重试，"
              "下一个登录时刻将自动登出重登");
    EXPECT_NE(msg.find("下一个登录时刻将自动登出重登"), std::string::npos)
        << "#791: the next login time recovers automatically; the copy must promise that";
    EXPECT_EQ(msg.find("本进程不会自动重试"), std::string::npos)
        << "#808: the old claim contradicts #791's automatic recovery";
}

TEST(LoginFailedMessageTest, LockoutSaysAutoRetryStopped) {
    // #791 / #808: 锁号三码 (75 / 143 / 4060) 命中时进程级标记会拦下后续自动登录与自动恢复,
    // 通用失败态的「下一个登录时刻自动恢复」在这一种情形下是假的 —— 只有它改说
    // 「已停止自动重试，需人工检查配置」。两个会怎样必须是两条互斥文案。
    const std::string generic = login_failed_message(TdFailureCode::LoginRejected, "x", false);
    const std::string lockout = login_failed_message(TdFailureCode::LoginRejected, "x", true);
    EXPECT_NE(generic, lockout);
    EXPECT_NE(generic.find("下一个登录时刻将自动登出重登"), std::string::npos) << generic;
    EXPECT_EQ(generic.find("已停止自动重试"), std::string::npos) << generic;
    EXPECT_NE(lockout.find("已停止自动重试，需人工检查配置"), std::string::npos) << lockout;
    EXPECT_EQ(lockout.find("下一个登录时刻"), std::string::npos) << lockout;
    EXPECT_EQ(lockout.rfind("交易登录失败（x），", 0), 0u) << lockout;
}

TEST(LoginFailedMessageTest, PropagatesScenarioVerbatim) {
    // 失败场景的说明原样带入, 不被归一成同一句通用文案。
    // 每条按**它自己的**原因码传: 统一传同一个码会让 code 参数对断言零作用 ——
    // 前缀逻辑改坏 (比如把超时前缀接到拒绝上) 时用例照绿。
    struct Case {
        TdFailureCode code;
        const char* reason;
        const char* prefix;
    };
    const Case cases[] = {
        {TdFailureCode::LoginRejected, "CTP:用户不存在", "交易登录失败"},
        {TdFailureCode::DayLoadFailed, "当日订单/成交基准装载失败", "交易登录失败"},
        {TdFailureCode::LoginParseError, "交易日无效（原始值 \"00000000\"）", "交易登录失败"},
        {TdFailureCode::LoginTimeout, "10 秒内未收到柜台的登录响应", "交易登录超时"},
    };
    for (const auto& c : cases) {
        const std::string msg = login_failed_message(c.code, c.reason, false);
        EXPECT_NE(msg.find(c.reason), std::string::npos) << c.reason;
        EXPECT_EQ(msg.rfind(c.prefix, 0), 0u) << "wrong prefix: " << msg;
    }
}

TEST(LoginFailedMessageTest, TimeoutUsesTimeoutPrefix) {
    // 超时与柜台拒绝同等对待 (ADR 0059 决策 5), 只有前缀措辞区分「谁没响应」。
    // 与 auth_failed_message 同构: 同一失败态、同一处置, 不分裂成两条文案模板。
    EXPECT_EQ(
        login_failed_message(TdFailureCode::LoginTimeout, "10 秒内未收到柜台的登录响应", false),
        "交易登录超时（10 秒内未收到柜台的登录响应），本次登录不再重试，"
        "下一个登录时刻将自动登出重登");
}

TEST(LoginFailedMessageTest, EmptyReasonOmitsParentheses) {
    // 空原因不得产出「（）」这种残缺文案; 逐字锁定, 防止改成 ASCII () 后静默通过.
    EXPECT_EQ(login_failed_message(TdFailureCode::LoginRejected, "", false),
              "交易登录失败，本次登录不再重试，下一个登录时刻将自动登出重登");
    EXPECT_EQ(login_failed_message(TdFailureCode::LoginTimeout, "", false),
              "交易登录超时，本次登录不再重试，下一个登录时刻将自动登出重登");
}

// ============================================================================
// connect_timeout_message (连接超时通知正文, #495 / ADR 0059 决策 7)
// ============================================================================

TEST(ConnectTimeoutMessageTest, SaysStayOfflineAndRetryDirectly) {
    // 连接超时是唯一不进失败态的失败: 账户回到未登录, 用户可以直接再发起登录。
    // 套用链内失败的「本次登录不再重试 + 下一个登录时刻自动恢复」会指错下一步 ——
    // 用户此刻在未登录状态, 可以直接重发, 不必等排程。
    const std::string msg = connect_timeout_message("30 秒内未连接上前置");
    EXPECT_EQ(msg, "交易连接超时（30 秒内未连接上前置），账户保持在未登录，可直接重新登录");
    EXPECT_EQ(msg.find("本次登录不再重试"), std::string::npos)
        << "connect timeout is not a login-chain failure: no auto-recovery consequence";
}

TEST(ConnectTimeoutMessageTest, EmptyReasonOmitsParentheses) {
    EXPECT_EQ(connect_timeout_message(""), "交易连接超时，账户保持在未登录，可直接重新登录");
}

// ============================================================================
// auth_failed_message (认证失败通知正文, #489 并入 #494)
// ============================================================================

TEST(AuthFailedMessageTest, RejectedIncludesReasonConsequenceAndRecovery) {
    // 认证失败停在 3/10「认证失败」(ADR 0059 决策 1) —— 界面本身已显示失败态,
    // 正文只需说清「柜台给了什么 + 下一步」; 后果不再是「看起来像正常」而是
    // 「本次登录不再重试, 下一个登录时刻自动登出重登」(#791 / #808)。
    // reason = CTP ErrorMsg 原文 (与 md 的 LoginRejected 同口径); 错误码走 last_error.error_id.
    const std::string msg =
        auth_failed_message(TdFailureCode::AuthRejected, "CTP:用户认证失败", false);
    EXPECT_EQ(msg, "认证失败（CTP:用户认证失败），本次登录不再重试，下一个登录时刻将自动登出重登");
    EXPECT_NE(msg.find("下一个登录时刻将自动登出重登"), std::string::npos)
        << "#791: the next login time recovers automatically; the copy must promise that";
}

TEST(AuthFailedMessageTest, LockoutSaysAutoRetryStopped) {
    // #808: 认证失败侧同样可能命中锁号三码 (4060 认证失败次数过多 IP 进禁止列表);
    // 命中时进程级标记拦下自动恢复, 文案必须改说「已停止自动重试, 需人工检查配置」。
    const std::string msg =
        auth_failed_message(TdFailureCode::AuthRejected, "CTP:认证失败次数过多", true);
    EXPECT_NE(msg.find("已停止自动重试，需人工检查配置"), std::string::npos) << msg;
    EXPECT_EQ(msg.find("下一个登录时刻"), std::string::npos) << msg;
}

TEST(AuthFailedMessageTest, TimeoutUsesTimeoutPrefix) {
    // 超时与柜台拒绝同等对待 (ADR 0059 决策 5), 只有前缀措辞区分「谁没响应」。
    EXPECT_EQ(auth_failed_message(TdFailureCode::AuthTimeout, "10 秒内未收到柜台的认证响应", false),
              "认证超时（10 秒内未收到柜台的认证响应），本次登录不再重试，"
              "下一个登录时刻将自动登出重登");
}

TEST(AuthFailedMessageTest, EmptyReasonOmitsParentheses) {
    // 空原因不得产出「（）」这种残缺文案; 逐字锁定, 防止改成 ASCII () 后静默通过.
    EXPECT_EQ(auth_failed_message(TdFailureCode::AuthRejected, "", false),
              "认证失败，本次登录不再重试，下一个登录时刻将自动登出重登");
    EXPECT_EQ(auth_failed_message(TdFailureCode::AuthTimeout, "", false),
              "认证超时，本次登录不再重试，下一个登录时刻将自动登出重登");
}

// ============================================================================
// settlement_confirm_failed_message / instruments_load_failed_message
// (登录链后段失败的通知正文, #488 / #496)
// ============================================================================

TEST(SettlementConfirmFailedMessageTest, IncludesReasonConsequenceAndRecovery) {
    // #496 起状态机停在 SettlementConfirmFailed (7/10「结算单确认失败」) —— 界面本身已显示
    // 失败阶段, 因此正文不再需要解释「看起来像正常」(那是 #488 回滚到 LoggedIn 时的说法);
    // 但它仍必须交代「会怎样 + 下一步」: 本次登录不再重试, 下一个登录时刻由排程自动恢复
    // (#791 / #808)。
    // #790 起超时不再进本失败态 (见 JudgeSettlementConfirmResponseTest / 会话级用例),
    // 本条文案只剩柜台拒绝/发送被拒一条路径。
    const std::string msg =
        settlement_confirm_failed_message("柜台拒绝，错误码 3：CTP:结算单确认失败", false);
    EXPECT_EQ(msg,
              "结算单确认失败（柜台拒绝，错误码 3：CTP:结算单确认失败），"
              "本次登录不再重试，下一个登录时刻将自动登出重登");
    // 通用失败态不得声称「已停止自动重试」——那是只有锁号三码才有的后果 (#808).
    EXPECT_EQ(msg.find("已停止自动重试"), std::string::npos) << msg;
}

TEST(SettlementConfirmFailedMessageTest, EmptyReasonOmitsParentheses) {
    // 空原因不得产出「（）」这种残缺文案; 逐字锁定, 防止改成 ASCII () 后静默通过.
    EXPECT_EQ(settlement_confirm_failed_message("", false),
              "结算单确认失败，本次登录不再重试，下一个登录时刻将自动登出重登");
}

TEST(InstrumentsLoadFailedMessageTest, IncludesReasonConsequenceAndRecovery) {
    const std::string msg = instruments_load_failed_message(TdFailureCode::InstrumentsRejected,
                                                            "查询 300 秒未收到最后一批响应", false);
    EXPECT_EQ(msg,
              "合约加载失败（查询 300 秒未收到最后一批响应），"
              "本次登录不再重试，下一个登录时刻将自动登出重登");
    EXPECT_NE(msg.find("下一个登录时刻将自动登出重登"), std::string::npos);
}

TEST(InstrumentsLoadFailedMessageTest, TimeoutUsesTimeoutPrefix) {
    EXPECT_EQ(instruments_load_failed_message(TdFailureCode::InstrumentsTimeout, "300 秒", false),
              "合约加载超时（300 秒），本次登录不再重试，下一个登录时刻将自动登出重登");
}

TEST(InstrumentsLoadFailedMessageTest, EmptyReasonOmitsParentheses) {
    EXPECT_EQ(instruments_load_failed_message(TdFailureCode::InstrumentsRejected, "", false),
              "合约加载失败，本次登录不再重试，下一个登录时刻将自动登出重登");
    EXPECT_EQ(instruments_load_failed_message(TdFailureCode::InstrumentsTimeout, "", false),
              "合约加载超时，本次登录不再重试，下一个登录时刻将自动登出重登");
}

TEST(LoginChainFailureMessageTest, SettlementAndInstrumentsMessagesAreDistinct) {
    // 两个阶段的两条文案不得串味: 用户看到的必须能区分「卡在结算确认」还是「卡在合约加载」
    // ——两者恢复动作相同但根因不同, 混成一句等于丢失定位信息.
    const std::string settlement = settlement_confirm_failed_message("x", false);
    const std::string instruments =
        instruments_load_failed_message(TdFailureCode::InstrumentsRejected, "x", false);
    EXPECT_NE(settlement, instruments);
    EXPECT_NE(settlement.find("结算单确认失败"), std::string::npos);
    EXPECT_EQ(settlement.find("合约加载失败"), std::string::npos);
    EXPECT_NE(instruments.find("合约加载失败"), std::string::npos);
    EXPECT_EQ(instruments.find("结算单确认失败"), std::string::npos);
}

TEST(LoginChainFailureMessageTest, LockoutFlagSwitchesConsequenceForEveryConstructor) {
    // #808: 锁号三码只该出现在认证/登录响应, 但进程级标记按**五个失败态**的
    // last_error.error_id 观察 (#791) —— 因此五个文案构造器都必须支持 lockout, 否则会
    // 出现「标记已停自动恢复、文案却承诺下一个登录时刻自动恢复」的不一致。
    const std::string kLockout = "已停止自动重试，需人工检查配置";
    const std::string kRecover = "下一个登录时刻将自动登出重登";
    const std::vector<std::string> lockout_messages = {
        auth_failed_message(TdFailureCode::AuthRejected, "x", true),
        login_failed_message(TdFailureCode::LoginRejected, "x", true),
        settlement_confirm_failed_message("x", true),
        instruments_load_failed_message(TdFailureCode::InstrumentsRejected, "x", true),
        position_query_failed_message(TdFailureCode::PositionRejected, "x", true),
    };
    for (const auto& msg : lockout_messages) {
        EXPECT_NE(msg.find(kLockout), std::string::npos) << msg;
        EXPECT_EQ(msg.find(kRecover), std::string::npos) << msg;
    }
    const std::vector<std::string> recover_messages = {
        auth_failed_message(TdFailureCode::AuthRejected, "x", false),
        login_failed_message(TdFailureCode::LoginRejected, "x", false),
        settlement_confirm_failed_message("x", false),
        instruments_load_failed_message(TdFailureCode::InstrumentsRejected, "x", false),
        position_query_failed_message(TdFailureCode::PositionRejected, "x", false),
    };
    for (const auto& msg : recover_messages) {
        EXPECT_EQ(msg.find(kLockout), std::string::npos) << msg;
        EXPECT_NE(msg.find(kRecover), std::string::npos) << msg;
    }
}

TEST(SettlementConfirmTimeoutTest, WatchdogIsLongerThanObservedLatency) {
    // 2026-11-26 诊断实测: 同一丢包前置上该响应耗时 13.5 s / 4.3 s。看门狗必须留足余量
    // —— 误判代价用户被迫重登 (本进程不在同一登录链内重试, #406), 所以只允许偏长不许偏短.
    EXPECT_EQ(kSettlementConfirmTimeout, std::chrono::seconds(60));
    EXPECT_GT(kSettlementConfirmTimeout, std::chrono::seconds(15))
        << "watchdog must clear the 13.5s worst observed latency with margin";
}

TEST(SettlementConfirmTimeoutTest, RetriesOnceBeforeContinuing) {
    // #790: 2026-12-11 现场实测柜台成功响应可晚于 60 秒看门狗 (75–199 秒),
    // 因此单次看门狗后必须再重发一次, 两次都无响应才继续登录 (置「结算单未确认」标记)。
    EXPECT_EQ(kSettlementConfirmMaxAttempts, 2) << "first send + exactly one resend";
}

// ============================================================================
// judge_settlement_confirm_response (#790)
// 响应接受判据 = 会话代际 + 同一会话交易日 + 仍在等待 (不再用 request_id)
// ============================================================================

TEST(JudgeSettlementConfirmResponseTest, AcceptsSameGenerationAndTradingDay) {
    EXPECT_EQ(judge_settlement_confirm_response(true, TdState::Confirming, "20261211", "20261211"),
              SettlementConfirmResponseVerdict::Accept);
}

TEST(JudgeSettlementConfirmResponseTest, AcceptsWhenTradingDayUnprovable) {
    // 柜台拒绝响应可能没有 settlement_info_confirm (ConfirmDate 为空): 不能因此把唯一一条
    // 拒绝响应丢掉 —— 那会把「柜台明确拒绝」误报成超时 (AC6)。
    EXPECT_EQ(judge_settlement_confirm_response(true, TdState::Confirming, "", "20261211"),
              SettlementConfirmResponseVerdict::Accept);
    EXPECT_EQ(judge_settlement_confirm_response(true, TdState::Confirming, "20261211", ""),
              SettlementConfirmResponseVerdict::Accept);
}

TEST(JudgeSettlementConfirmResponseTest, RejectsStaleGeneration) {
    // 断线重连后旧会话的迟到响应: 即使状态又回到 Confirming 也必须丢弃。
    EXPECT_EQ(judge_settlement_confirm_response(false, TdState::Confirming, "20261211", "20261211"),
              SettlementConfirmResponseVerdict::StaleGeneration);
}

TEST(JudgeSettlementConfirmResponseTest, RejectsWhenNoLongerWaiting) {
    // 已收口 / 已停在失败态 / 已带标记继续登录: 都不再接受响应。
    EXPECT_EQ(judge_settlement_confirm_response(true, TdState::SettlementConfirmFailed, "20261211",
                                                "20261211"),
              SettlementConfirmResponseVerdict::NotWaiting);
    EXPECT_EQ(judge_settlement_confirm_response(true, TdState::LoadingInstruments, "20261211",
                                                "20261211"),
              SettlementConfirmResponseVerdict::NotWaiting);
    EXPECT_EQ(judge_settlement_confirm_response(true, TdState::Idle, "20261211", "20261211"),
              SettlementConfirmResponseVerdict::NotWaiting);
}

TEST(JudgeSettlementConfirmResponseTest, ReportsOtherTradingDay) {
    // 判定层回答「交易日不符」; 会话层目前按 WARN + 接受处理 (CTP ConfirmDate 语义未经
    // 实机确认, 夜盘会话交易日与自然日可能不同 —— 严格丢弃会把正常夜盘登录误判成未确认)。
    EXPECT_EQ(judge_settlement_confirm_response(true, TdState::Confirming, "20261210", "20261211"),
              SettlementConfirmResponseVerdict::OtherTradingDay);
}

TEST(JudgeSettlementConfirmResponseTest, ReasonStringsAreStable) {
    EXPECT_STREQ(settlement_confirm_response_reason(SettlementConfirmResponseVerdict::Accept),
                 "accept");
    EXPECT_STREQ(
        settlement_confirm_response_reason(SettlementConfirmResponseVerdict::StaleGeneration),
        "stale_generation");
    EXPECT_STREQ(settlement_confirm_response_reason(SettlementConfirmResponseVerdict::NotWaiting),
                 "not_waiting");
    EXPECT_STREQ(
        settlement_confirm_response_reason(SettlementConfirmResponseVerdict::OtherTradingDay),
        "other_trading_day");
}

// ============================================================================
// position_query_retry_allowed / position_query_failed_message
// (基准持仓查询有限重试策略, ADR 0049 决策 3)
// ============================================================================

TEST(PositionQueryRetryTest, RetriesUntilBudgetExhausted) {
    // 语义: retries_done = 已重试次数 (0 = 首次尝试刚失败). 预算 = 3 次重试,
    // 即总尝试 4 次; 第 4 次失败后不再重试 (重试耗尽 → 登录失败).
    EXPECT_EQ(kPositionQueryMaxRetries, 3) << "ADR 0049: retry 3 times, 3s apart";
    EXPECT_TRUE(position_query_retry_allowed(0));
    EXPECT_TRUE(position_query_retry_allowed(1));
    EXPECT_TRUE(position_query_retry_allowed(kPositionQueryMaxRetries - 1));
    EXPECT_FALSE(position_query_retry_allowed(kPositionQueryMaxRetries));
    EXPECT_FALSE(position_query_retry_allowed(kPositionQueryMaxRetries + 1));
}

TEST(PositionQueryRetryTest, NegativeCounterIsNotTreatedAsUnlimited) {
    // 防御: 计数被写坏成负值时同样不再追加重试 (返回 false 由调用方判失败),
    // 不能因为 -1 < 3 就退化成无限重试.
    EXPECT_FALSE(position_query_retry_allowed(-1));
}

TEST(PositionQueryRetryTest, IntervalIsThreeSeconds) {
    // 3 秒节奏: ADR 0049 决策 3, 沿用旧版 DzTrader3 的节奏 (#413).
    EXPECT_EQ(kPositionQueryRetryInterval, std::chrono::seconds(3));
}

TEST(PositionQueryFailedMessageTest, StatesReasonAndConsequence) {
    // #790: 停在 PositionQueryFailed 后, 卡片由 last_error 展示原因; 本通知正文汇报
    // 「发生了什么 + 会怎样 + 下一步」, 与其余失败出口同一形状 (唯一实现 failure_message)。
    // #808: 会怎样 = 本次登录不再重试, 下一个登录时刻排程自动登出重登 (#791)。
    const std::string msg = position_query_failed_message(
        TdFailureCode::PositionRejected, "柜台返回错误，错误码 3：CTP:查询失败", false);
    EXPECT_EQ(msg,
              "持仓查询失败（柜台返回错误，错误码 3：CTP:查询失败），本次登录不再重试，"
              "下一个登录时刻将自动登出重登");
}

TEST(PositionQueryFailedMessageTest, TimeoutUsesTimeoutPrefix) {
    // 超时与柜台拒绝同等对待 (ADR 0059 决策 5): 只改前缀措辞, 处置完全一致。
    const std::string msg = position_query_failed_message(
        TdFailureCode::PositionTimeout, "300 秒内未收到柜台的持仓查询响应", false);
    EXPECT_EQ(msg.find("持仓查询超时（"), 0u) << msg;
    EXPECT_EQ(msg.find("持仓查询失败"), std::string::npos) << msg;
    EXPECT_NE(msg.find("下一个登录时刻将自动登出重登"), std::string::npos) << msg;
}

TEST(PositionQueryFailedMessageTest, EmptyReasonOmitsParentheses) {
    const std::string msg =
        position_query_failed_message(TdFailureCode::PositionRejected, "", false);
    EXPECT_EQ(msg.find("（）"), std::string::npos)
        << "an empty reason must not leave empty brackets";
    EXPECT_EQ(msg.find("持仓查询失败，本次登录不再重试"), 0u) << msg;
}

TEST(PositionQueryTimeoutTest, WatchdogIsFiveMinutes) {
    // 登录阶段单次尝试的兜底 (与资金查询看门狗同量级); 超时计入重试预算。
    EXPECT_EQ(kPositionQueryTimeout, std::chrono::minutes(5));
}

// ============================================================================
// judge_report_trading_day / report_trading_day_reason
// (回报交易日校验, ADR 0049 决策 5, #423)
// ============================================================================

namespace {
/// 会话交易日取 2026-10-09 的距纪元天数 (与真实日历解耦的固定锚).
int32_t session_day() { return dztrader::Date{2026, 10, 9}.days_since_epoch(); }
}  // namespace

TEST(ReportTradingDayVerdictTest, MatchWhenEqual) {
    // 唯一可接受的分支: 回报自证等于会话交易日.
    EXPECT_EQ(judge_report_trading_day(session_day(), "20261009"), ReportTradingDayVerdict::Match);
}

TEST(ReportTradingDayVerdictTest, MismatchWhenDifferentDay) {
    // 真跨日 (期货公司没在日切时断连): 回报交易日前进/后退都判死, 不引入方向.
    EXPECT_EQ(judge_report_trading_day(session_day(), "20261012"),
              ReportTradingDayVerdict::Mismatch);
    EXPECT_EQ(judge_report_trading_day(session_day(), "20261008"),
              ReportTradingDayVerdict::Mismatch);
}

TEST(ReportTradingDayVerdictTest, EmptyWhenReportDayMissing) {
    // 空串 = 回报没带交易日; nullptr 防御性同判 (事件结构体正常不会为 null).
    EXPECT_EQ(judge_report_trading_day(session_day(), ""), ReportTradingDayVerdict::Empty);
    EXPECT_EQ(judge_report_trading_day(session_day(), nullptr), ReportTradingDayVerdict::Empty);
}

TEST(ReportTradingDayVerdictTest, UnparsableForMalformedDay) {
    // 长度/字符/日历三类非法都必须判死 —— 拍板: 不退回会话交易日, 宁可多登出一次.
    for (const char* bad : {"2026109", "202610091", "2026-10-09", "2026/10/09", "abcdefgh",
                            "20261309", "20261032", "00000000"}) {
        EXPECT_EQ(judge_report_trading_day(session_day(), bad), ReportTradingDayVerdict::Unparsable)
            << bad;
    }
}

TEST(ReportTradingDayVerdictTest, SessionUnknownTakesPrecedence) {
    // 会话交易日未建立 (0 = dztrader::Date::INVALID.days_since_epoch(), 负数 / INT32_MIN 哨兵):
    // 无法自证, 先于报文内容判死. 即便报文本身合法/空, 结论都是 SessionUnknown
    // (会话状态异常是更可操作的证据).
    for (int32_t unknown : {0, -1, std::numeric_limits<int32_t>::min()}) {
        EXPECT_EQ(judge_report_trading_day(unknown, "20261009"),
                  ReportTradingDayVerdict::SessionUnknown);
        EXPECT_EQ(judge_report_trading_day(unknown, ""), ReportTradingDayVerdict::SessionUnknown);
    }
}

TEST(ReportTradingDayReasonTest, StableLowerSnakeStrings) {
    // 字符串是日志/检索口径 (契约 §7 的 reason), 与枚举名解耦: 逐字锁定, 改名不得静默漂移.
    EXPECT_EQ(std::string(report_trading_day_reason(ReportTradingDayVerdict::Match)), "match");
    EXPECT_EQ(std::string(report_trading_day_reason(ReportTradingDayVerdict::SessionUnknown)),
              "session_unknown");
    EXPECT_EQ(std::string(report_trading_day_reason(ReportTradingDayVerdict::Empty)), "empty");
    EXPECT_EQ(std::string(report_trading_day_reason(ReportTradingDayVerdict::Unparsable)),
              "unparsable");
    EXPECT_EQ(std::string(report_trading_day_reason(ReportTradingDayVerdict::Mismatch)),
              "mismatch");
}

// ============================================================================
// cross_day_logout_message (判死时的 UI 通知正文, #423)
// ============================================================================

TEST(CrossDayLogoutMessageTest, MismatchNamesBothDays) {
    // 不一致场景必须给出「会话哪一天 / 回报哪一天」两个可比对的事实, 否则运维无法区分
    // 真跨日与柜台脏数据。
    const std::string msg =
        cross_day_logout_message(ReportTradingDayVerdict::Mismatch, session_day(), "20261012");
    EXPECT_NE(msg.find("20261009"), std::string::npos) << msg;
    EXPECT_NE(msg.find("20261012"), std::string::npos) << msg;
    EXPECT_NE(msg.find("不一致"), std::string::npos) << msg;
    EXPECT_NE(msg.find("已主动登出"), std::string::npos) << msg;
}

TEST(CrossDayLogoutMessageTest, EachVerdictExplainsItsOwnCause) {
    EXPECT_NE(cross_day_logout_message(ReportTradingDayVerdict::Empty, session_day(), "")
                  .find("未携带交易日"),
              std::string::npos);
    EXPECT_NE(
        cross_day_logout_message(ReportTradingDayVerdict::Unparsable, session_day(), "2026100X")
            .find("2026100X"),
        std::string::npos);
    EXPECT_NE(cross_day_logout_message(ReportTradingDayVerdict::SessionUnknown, 0, "20261009")
                  .find("未建立"),
              std::string::npos);
}

TEST(CrossDayLogoutMessageTest, UnknownSessionDayIsNotRenderedAsEpoch) {
    // 会话交易日不可用时不得把 0 渲染成 1970-01-01 这种假证据。
    const std::string msg =
        cross_day_logout_message(ReportTradingDayVerdict::SessionUnknown, 0, "20261009");
    EXPECT_EQ(msg.find("19700101"), std::string::npos) << msg;
}

TEST(CrossDayLogoutMessageTest, DoesNotPromiseOperationsTheUiLacks) {
    // 与 login_failed_message 同一口径: WebUI 没有 td 连接/断开入口 (#409),
    // 只陈述「已主动登出 + 会等自动登录」, 不让用户去做做不到的操作。
    for (auto verdict :
         {ReportTradingDayVerdict::Mismatch, ReportTradingDayVerdict::Empty,
          ReportTradingDayVerdict::Unparsable, ReportTradingDayVerdict::SessionUnknown}) {
        const std::string msg = cross_day_logout_message(verdict, session_day(), "20261012");
        EXPECT_EQ(msg.find("请登出"), std::string::npos) << msg;
        EXPECT_EQ(msg.find("请重新登录"), std::string::npos) << msg;
        EXPECT_NE(msg.find("自动登录"), std::string::npos) << msg;
    }
}

// ============================================================================
// route_query_error (ADR 0055 / #457): OnRspError 按在途查询 request id 归位
// ============================================================================

TEST(RouteQueryErrorTest, RoutesByInFlightQueryRequestId) {
    EXPECT_EQ(route_query_error(11, 11, 12, 13), QueryErrorTarget::Instrument);
    EXPECT_EQ(route_query_error(12, 11, 12, 13), QueryErrorTarget::Position);
    EXPECT_EQ(route_query_error(13, 11, 12, 13), QueryErrorTarget::TradingAccount);
}

TEST(RouteQueryErrorTest, RoutesRuntimeAccountRequestIdToTradingAccount) {
    // 运行期资金刷新使用独立在途 id（与登录链共用 TradingAccount 目标，会话再按 id 区分）。
    EXPECT_EQ(route_query_error(14, 11, 12, 13, 14), QueryErrorTarget::TradingAccount);
    EXPECT_EQ(route_query_error(14, 11, 12, 13, 0), QueryErrorTarget::None);
}

TEST(RouteQueryErrorTest, UnmatchedRequestIdIsNone) {
    EXPECT_EQ(route_query_error(99, 11, 12, 13), QueryErrorTarget::None);
}

TEST(RouteQueryErrorTest, InvalidRequestIdIsNone) {
    // 0 / 负数视为无效（测试与未登录会话的默认值），不参与匹配，避免把无关错误
    // 路由到默认 id=0 的查询链。
    EXPECT_EQ(route_query_error(0, 11, 12, 13), QueryErrorTarget::None);
    EXPECT_EQ(route_query_error(-1, 11, 12, 13), QueryErrorTarget::None);
    EXPECT_EQ(route_query_error(0, 0, 0, 0), QueryErrorTarget::None);
}

TEST(RouteQueryErrorTest, FirstMatchWinsInFixedOrder) {
    // 生产环境 request id 单调递增、绝不重复；若配置异常出现重复 id，按固定顺序
    // （持仓 -> 合约 -> 资金）取第一个，行为确定、可测试。
    EXPECT_EQ(route_query_error(7, 7, 7, 7), QueryErrorTarget::Position);
}

TEST(RouteQueryErrorTest, RoutesSettlementQueryRequestId) {
    // #739: 登录收尾的结算单查询有独立在途 id，OnRspError 必须能归位到它，
    // 否则「查询未就绪」类通用错误会被当成无关请求只记日志、结算单查询只能等超时。
    EXPECT_EQ(route_query_error(15, 11, 12, 13, 0, 15), QueryErrorTarget::Settlement);
    EXPECT_EQ(route_query_error(15, 11, 12, 13, 0, 0), QueryErrorTarget::None);
}

TEST(RouteQueryErrorTest, RoutesSettlementConfirmRequestId) {
    // #790: 结算确认的请求号也必须归位 —— 柜台经 OnRspError 拒绝它时, 不归位就会整条丢弃,
    // 只能等 60 秒看门狗误报「超时」, 柜台给的真实错误码与原因全部丢失 (AC6)。
    EXPECT_EQ(route_query_error(16, 11, 12, 13, 0, 15, 16), QueryErrorTarget::SettlementConfirm);
    EXPECT_EQ(route_query_error(16, 11, 12, 13, 0, 15, 0), QueryErrorTarget::None);
    // 与结算单查询 id 互不串位: 两个 id 同时在场时各归各的。
    EXPECT_EQ(route_query_error(15, 11, 12, 13, 0, 15, 16), QueryErrorTarget::Settlement);
}

TEST(RouteQueryErrorTest, RoutesRuntimeTransferSerialRequestId) {
    // #933: 运行期转账流水查询有独立在途 id（第 8 参数），与资金刷新/结算单互不串位。
    EXPECT_EQ(route_query_error(17, 11, 12, 13, 14, 15, 16, 17), QueryErrorTarget::TransferSerial);
    EXPECT_EQ(route_query_error(17, 11, 12, 13, 0, 0, 0, 0), QueryErrorTarget::None);
    // 0 = 未在途：回显 0 不算匹配（迟到/默认值不得路由）。
    EXPECT_EQ(route_query_error(0, 11, 12, 13, 0, 0, 0, 0), QueryErrorTarget::None);
    EXPECT_EQ(route_query_error(-1, 11, 12, 13, 0, 0, 0, -1), QueryErrorTarget::None);
    // 与其余在途 id 同时在场时各归各的。
    EXPECT_EQ(route_query_error(14, 11, 12, 13, 14, 15, 16, 17), QueryErrorTarget::TradingAccount);
    EXPECT_EQ(route_query_error(16, 11, 12, 13, 14, 15, 16, 17),
              QueryErrorTarget::SettlementConfirm);
    EXPECT_EQ(route_query_error(15, 11, 12, 13, 14, 15, 16, 17), QueryErrorTarget::Settlement);
}

// ============================================================================
// 结算单原文拼接 (#739): 分片按 SequenceNo 稳定排序后**逐字节**拼接, 空片不引入字符
// ============================================================================

TEST(SettlementContentTest, ConcatenatesMultipleFragmentsInArrivalOrder) {
    // 分片是按字节切开的, 单个分片自身可能不是完整 UTF-8 字符 —— 拼接结果必须是
    // 原样字节流的串联, 不得插入分隔符 / 不得 trim。
    EXPECT_EQ(concat_settlement_fragments({"第一段\n", "第二段", "\nEND"}), "第一段\n第二段\nEND");
}

TEST(SettlementContentTest, SingleFragmentIsReturnedVerbatim) {
    EXPECT_EQ(concat_settlement_fragments({"  单一分片 内容  "}), "  单一分片 内容  ");
}

TEST(SettlementContentTest, EmptyFragmentsProduceEmptyText) {
    EXPECT_EQ(concat_settlement_fragments({}), "");
    EXPECT_EQ(concat_settlement_fragments({"", "", ""}), "");
}

TEST(SettlementContentTest, AccumulatorIgnoresEmptyFragmentsButKeepsOrder) {
    SettlementStatementAccumulator acc;
    EXPECT_TRUE(acc.empty());
    acc.add(1, "");
    EXPECT_TRUE(acc.empty()) << "空片不计入分片数";
    EXPECT_EQ(acc.fragment_count(), 0u);
    acc.add(1, "A");
    acc.add(2, "");
    acc.add(3, "B");
    EXPECT_FALSE(acc.empty());
    EXPECT_EQ(acc.fragment_count(), 2u);
    EXPECT_EQ(acc.text(), "AB");
    EXPECT_EQ(acc.text(), "AB") << "text() 不得消费累积器（重复取同一结果）";
    acc.clear();
    EXPECT_TRUE(acc.empty());
    EXPECT_EQ(acc.text(), "");
}

TEST(SettlementContentTest, AccumulatorSortsFragmentsBySequenceNo) {
    // CTP 不承诺分片到达顺序（ctp-6713-api 技能 patterns.md §8）：乱序到达时必须按
    // SequenceNo 重排后再拼接，否则得到乱序文本。
    SettlementStatementAccumulator acc;
    acc.add(3, "third");
    acc.add(1, "first");
    acc.add(2, "second");
    EXPECT_EQ(acc.text(), "firstsecondthird");

    // 序号相同 / 缺失（0）时 stable_sort 保持到达顺序 —— 与「按到达顺序拼接」等价。
    SettlementStatementAccumulator same_seq;
    same_seq.add(0, "A");
    same_seq.add(0, "B");
    same_seq.add(0, "C");
    EXPECT_EQ(same_seq.text(), "ABC");
}

TEST(SettlementContentTest, AccumulatorKeepsRawBytesSpanningFragmentBoundary) {
    // 模拟 GBK「中」被切在两个分片边界（0xD6 / 0xD0）：拼接必须还原原始字节串，
    // 至于整体能否解码由会话层一次性转换负责（逐片转码会在这里产生替换符）。
    const std::string first_byte("\xD6", 1);
    const std::string second_byte("\xD0", 1);
    SettlementStatementAccumulator acc;
    acc.add(1, first_byte);
    acc.add(2, second_byte);
    EXPECT_EQ(acc.text(), first_byte + second_byte);

    // 乱序到达时按 SequenceNo 重排后仍是同一原始字节流。
    SettlementStatementAccumulator reversed;
    reversed.add(2, second_byte);
    reversed.add(1, first_byte);
    EXPECT_EQ(reversed.text(), first_byte + second_byte);
}

// ============================================================================
// 账户维度通知（ADR 0080 决策 3/5/6）+ 展示名回落（ADR 0056 决策 3/4）
// ============================================================================

TEST(AccountDisplayNameTest, TrimsAccountName) {
    // trim 在读取时做（配置层存原值，ADR 0056 决策 3）：正文里不得出现首尾空白。
    EXPECT_EQ(account_display_name("960390088", "  主力账户\t"), "主力账户");
}

TEST(AccountDisplayNameTest, FallsBackToAccountIdWhenNameEmpty) {
    // 未设置 account_name = 用 account_id；这是「账户 X 登录成功」默认形态。
    EXPECT_EQ(account_display_name("960390088", ""), "960390088");
}

TEST(AccountDisplayNameTest, FallsBackToAccountIdWhenNameIsOnlyWhitespace) {
    // 只有空白 = 未设置（trim 后为空），同样回落 account_id —— 与配置唯一性键
    // effective_account_name_key 的回落口径一致，避免正文出现「账户   登录成功」。
    EXPECT_EQ(account_display_name("960390088", " \t\r\n\f\v "), "960390088");
}

TEST(AccountNotificationMessageTest, LoginSuccessUsesDisplayName) {
    EXPECT_EQ(account_login_success_message("主力账户"), "账户 主力账户 登录成功");
}

TEST(AccountNotificationMessageTest, LogoutUsesDisplayName) {
    EXPECT_EQ(account_logout_message("主力账户"), "账户 主力账户 已登出");
}

TEST(AccountNotificationMessageTest, InstrumentsQueriedReportsCountOnly) {
    // ADR 0080 决策 6：只报条数，**不承诺「已写入」**——sync_instruments 默认 false 时不落库。
    const std::string message = instruments_queried_message("主力账户", 17465);
    EXPECT_EQ(message, "账户 主力账户 查询到 17465 个合约");
    EXPECT_EQ(message.find("已写入"), std::string::npos) << message;
}

TEST(AccountNotificationMessageTest, InstrumentsQueriedZeroIsStillReported) {
    // 0 条也是查询结果（账户没权限 / 无合约），不能因为「没数据」就不发通知。
    EXPECT_EQ(instruments_queried_message("acc1", 0), "账户 acc1 查询到 0 个合约");
}

TEST(AccountNotificationMessageTest, MessagesAreProseWithoutLogFields) {
    // 通知正文是纯 prose（review-checklist §2.6）：不得混进 `| k=v` 日志形态。
    for (const std::string& message :
         {account_login_success_message("acc1"), account_logout_message("acc1"),
          instruments_queried_message("acc1", 3)}) {
        EXPECT_EQ(message.find(" | "), std::string::npos) << message;
    }
}

TEST(AccountNotificationMessageTest, OrderRejectedMessageCarriesDisplayNameAndRawCtpError) {
    // ADR 0093 决策 2：正文直接带账户展示名、可得的合约/订单引用与 CTP 原始码/原文，
    // 不做错误码分类或翻译。
    const std::string message = order_rejected_message("主力账户", "cu2412", "000000000042", 30,
                                                       "close today position insufficient");
    EXPECT_EQ(message,
              "下单被拒：账户 主力账户 合约 cu2412 订单引用 000000000042 错误码 30："
              "close today position insufficient");
}

TEST(AccountNotificationMessageTest, OrderRejectedMessageOmitsUnavailableFields) {
    // input_order 缺失时没有合约/订单引用：不填占位，只保留账户与错误码/原文。
    const std::string message = order_rejected_message("acc1", "", "", 50, "CTP:平今仓位不足");
    EXPECT_EQ(message, "下单被拒：账户 acc1 错误码 50：CTP:平今仓位不足");
    EXPECT_EQ(message.find("合约"), std::string::npos) << message;
    EXPECT_EQ(message.find("订单引用"), std::string::npos) << message;
    EXPECT_EQ(message.find(" | "), std::string::npos) << message;
}

// ============================================================================
// 改密失败原因脱敏（契约 td-account-ops 安全约束 / #931）
// ============================================================================

TEST(PasswordUpdateRedactionTest, ReplacesOldPasswordOccurrences) {
    EXPECT_EQ(redact_password_update_secrets("bad old password OldPw1", "OldPw1", "NewPw1"),
              "bad old password ******");
}

TEST(PasswordUpdateRedactionTest, ReplacesNewPasswordOccurrences) {
    EXPECT_EQ(redact_password_update_secrets("new echo NewPw1 rejected", "OldPw1", "NewPw1"),
              "new echo ****** rejected");
}

TEST(PasswordUpdateRedactionTest, ReplacesBothAndRepeatedOccurrences) {
    EXPECT_EQ(redact_password_update_secrets("old=OldPw1 new=NewPw1 old=OldPw1 new=NewPw1",
                                             "OldPw1", "NewPw1"),
              "old=****** new=****** old=****** new=******");
}

TEST(PasswordUpdateRedactionTest, EmptySecretsNeverParticipate) {
    EXPECT_EQ(redact_password_update_secrets("nothing to hide", "", ""), "nothing to hide");
    EXPECT_EQ(redact_password_update_secrets("old=OldPw1 new=NewPw1", "OldPw1", ""),
              "old=****** new=NewPw1");
    EXPECT_EQ(redact_password_update_secrets("old=OldPw1 new=NewPw1", "", "NewPw1"),
              "old=OldPw1 new=******");
}

TEST(PasswordUpdateRedactionTest, NoMatchLeavesMessageUnchanged) {
    EXPECT_EQ(redact_password_update_secrets("CTP:资金不足，无法开仓", "OldPw1", "NewPw1"),
              "CTP:资金不足，无法开仓");
    EXPECT_EQ(redact_password_update_secrets("", "OldPw1", "NewPw1"), "");
}

TEST(PasswordUpdateRedactionTest, MaskSecretBoundaryDoesNotLoop) {
    // secret 本身等于掩码（或含 `*`）时替换结果仍是掩码，不得递归替换/死循环。
    EXPECT_EQ(redact_password_update_secrets("echo ****** done", "******", "NewPw1"),
              "echo ****** done");
    EXPECT_EQ(redact_password_update_secrets("echo ****** and ******", "******", "******"),
              "echo ****** and ******");
    EXPECT_EQ(redact_password_update_secrets("a*b a*b", "a*b", "x*y"), "****** ******");
}

TEST(PasswordUpdateRedactionTest, PrefersLongerSecretAtSamePosition) {
    EXPECT_EQ(redact_password_update_secrets("abcd", "abc", "abcd"), "******");
    EXPECT_EQ(redact_password_update_secrets("abcd", "abcd", "bc"), "******");
}

// ============================================================================
// 出入金结果通知（契约 td-account-ops「出入金」/ #932）
// ============================================================================

TEST(TransferNotificationTest, FailureReasonFallsBackToErrorCode) {
    // 改密与出入金共用同一失败原因兜底 helper（#932 R1）。
    EXPECT_EQ(result_failure_reason("bank rejected", 55), "bank rejected");
    EXPECT_EQ(result_failure_reason("", 55), "错误码 55");
    EXPECT_EQ(result_failure_reason("", 1), "错误码 1");
}

TEST(TransferNotificationTest, RedactTransferSecretsMasksBothPasswords) {
    EXPECT_EQ(redact_transfer_secrets("bad pw1 and pw2 rejected", "pw1", "pw2"),
              "bad ****** and ****** rejected");
    EXPECT_EQ(redact_transfer_secrets("bad bank-secret-pw", "bank-secret-pw", "future-secret-pw"),
              "bad ******");
    EXPECT_EQ(redact_transfer_secrets("no secrets here", "pw1", "pw2"), "no secrets here");
    EXPECT_EQ(redact_transfer_secrets("pw1 pw1", "pw1", ""), "****** ******");
    EXPECT_EQ(redact_transfer_secrets("", "", ""), "");
}

TEST(TransferNotificationTest, DirectionLabels) {
    EXPECT_STREQ(transfer_direction_label("202001"), "入金");
    EXPECT_STREQ(transfer_direction_label("202002"), "出金");
    EXPECT_STREQ(transfer_direction_label("202003"), "转账");
    EXPECT_STREQ(transfer_direction_label(""), "转账");
}

TEST(TransferNotificationTest, MessagesMatchContractWording) {
    EXPECT_EQ(transfer_failed_message("acc1", "202001", 10000.0, "bank rejected"),
              "交易账户 acc1 入金 10000.00 元失败：bank rejected");
    EXPECT_EQ(transfer_failed_message("主账户", "202002", 1234.5, "错误码 55"),
              "交易账户 主账户 出金 1234.50 元失败：错误码 55");
    EXPECT_EQ(transfer_success_message("acc1", "202001", 10000.0),
              "交易账户 acc1 入金 10000.00 元成功");
    EXPECT_EQ(transfer_success_message("acc1", "202002", 500.0),
              "交易账户 acc1 出金 500.00 元成功");
    EXPECT_EQ(transfer_reversed_message("acc1", "202001", 10000.0),
              "交易账户 acc1 入金 10000.00 元已被冲正");
    EXPECT_EQ(transfer_reversed_message("acc1", "202002", 500.0),
              "交易账户 acc1 出金 500.00 元已被冲正");
}

TEST(TransferNotificationTest, BankInitiatedMessagesMatchContractWording) {
    EXPECT_EQ(bank_transfer_initiated_message("acc1", "202001", 10000.0),
              "交易账户 acc1 银行发起入金 10000.00 元成功");
    EXPECT_EQ(bank_transfer_initiated_message("主账户", "202002", 1234.5),
              "交易账户 主账户 银行发起出金 1234.50 元成功");
    EXPECT_EQ(bank_transfer_initiated_failed_message("acc1", "202001", 10000.0, "bank rejected"),
              "交易账户 acc1 银行发起入金 10000.00 元失败：bank rejected");
    EXPECT_EQ(bank_transfer_initiated_failed_message("acc1", "202002", 0.5, "错误码 55"),
              "交易账户 acc1 银行发起出金 0.50 元失败：错误码 55");
    EXPECT_EQ(bank_transfer_initiated_reversed_message("acc1", "202001", 10000.0),
              "交易账户 acc1 银行发起入金 10000.00 元已被冲正");
    EXPECT_EQ(bank_transfer_initiated_reversed_message("主账户", "202002", 1234.5),
              "交易账户 主账户 银行发起出金 1234.50 元已被冲正");
}

TEST(TransferNotificationTest, RepealAndManualRepealMessagesMatchContractWording) {
    EXPECT_EQ(transfer_repeal_failed_message("acc1", "202001", 10000.0, "bank rejected"),
              "交易账户 acc1 入金 10000.00 元冲正失败：bank rejected");
    EXPECT_EQ(transfer_repeal_failed_message("主账户", "202002", 1234.5, "错误码 55"),
              "交易账户 主账户 出金 1234.50 元冲正失败：错误码 55");
    EXPECT_EQ(transfer_repeal_failed_message("acc1", "202003", 10.0, "other"),
              "交易账户 acc1 转账 10.00 元冲正失败：other");
    EXPECT_EQ(transfer_manual_repeal_failed_message("acc1", "202001", 500.0, "bank rejected"),
              "交易账户 acc1 入金 500.00 元手工冲正失败：bank rejected");
    EXPECT_EQ(transfer_manual_repeal_failed_message("主账户", "202002", 12.5, "错误码 1"),
              "交易账户 主账户 出金 12.50 元手工冲正失败：错误码 1");
    EXPECT_EQ(transfer_manual_repeal_failed_message("acc1", "202001", std::nullopt, "错误码 1"),
              "交易账户 acc1 入金 手工冲正失败：错误码 1");
    EXPECT_EQ(transfer_manual_repeal_failed_message("主账户", "202002", std::nullopt, "rejected"),
              "交易账户 主账户 出金 手工冲正失败：rejected");
}

// ============================================================================
// 下单失败通知正文（ADR 0098 决策 3/4；#1310）
// ============================================================================

TEST(OrderFailedMessageTest, CarriesDisplayNameAccountIdContractOrderAndReason) {
    // 展示名与账户 ID 不同：括注账户 ID；全字段按固定顺序拼接。
    const std::string message =
        order_failed_message("测试账户", "acc1", "IF2506", 42, "000000000002", "部分委托发送失败");
    EXPECT_EQ(message,
              "下单失败：账户 测试账户（acc1） 合约 IF2506 订单号 42 订单引用 000000000002："
              "部分委托发送失败");
}

TEST(OrderFailedMessageTest, DoesNotRepeatAccountIdWhenEqualToDisplayName) {
    // 未配置展示名（回落账户 ID）→ 不括注（避免「账户 acc1（acc1）」）。
    const std::string message =
        order_failed_message("acc1", "acc1", "IF2506", 9001, "", "账户未连接");
    EXPECT_EQ(message, "下单失败：账户 acc1 合约 IF2506 订单号 9001：账户未连接");
    EXPECT_EQ(message.find("（acc1）"), std::string::npos) << message;
}

TEST(OrderFailedMessageTest, OmitsEmptyFieldsAndZeroOrderId) {
    // 合约/订单号/订单引用不可得（或订单号为 0）时不填占位，仅保留账户与原因。
    EXPECT_EQ(order_failed_message("acc1", "acc1", "", 0, "", "交易未就绪"),
              "下单失败：账户 acc1：交易未就绪");
    EXPECT_EQ(order_failed_message("主力", "960390088", "", 0, "", "AUTO 顺序表非法"),
              "下单失败：账户 主力（960390088）：AUTO 顺序表非法");
}

TEST(OrderFailedMessageTest, CarriesPartialMappingFailureReason) {
    const std::string message =
        order_failed_message("主力账户", "acc1", "rb2701", 712, "2",
                             "部分委托无法映射为柜台委托（已发出 1 笔 / 计划 3 笔）");
    EXPECT_EQ(message,
              "下单失败：账户 主力账户（acc1） 合约 rb2701 订单号 712 订单引用 2："
              "部分委托无法映射为柜台委托（已发出 1 笔 / 计划 3 笔）");
}
