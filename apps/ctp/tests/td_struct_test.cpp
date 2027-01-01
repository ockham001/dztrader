#include <gtest/gtest.h>

#include <cstddef>

#include <dztrader/structs.h>
#include <dztrader/core/core_struct.h>

// ============================================================================
// TD POD 结构布局测试 (dztd_ctp 用)
// 验证 8 字节对齐 + 大小为 8 倍数 + 关键字段偏移
// ============================================================================

TEST(TdStructTest, AccountStatusLayout) {
    static_assert(alignof(dztrader::AccountStatus) == 8);
    static_assert(sizeof(dztrader::AccountStatus) == 104);
    static_assert(sizeof(dztrader::AccountStatus) ==
                  sizeof(dztrader::__dz_internal_packed_AccountStatus));
    // 关键字段偏移 (跨进程 SHM payload 布局): account_id[32] + gateway_name[64] + date + state
    static_assert(offsetof(dztrader::AccountStatus, account_id) == 0);
    static_assert(offsetof(dztrader::AccountStatus, gateway_name) == 32);
    static_assert(offsetof(dztrader::AccountStatus, date) == 96);
    static_assert(offsetof(dztrader::AccountStatus, state) == 100);
}

TEST(TdStructTest, AccountStatusReqLayout) {
    static_assert(alignof(dztrader::AccountStatusReq) == 8);
    static_assert(sizeof(dztrader::AccountStatusReq) == 32);
}
