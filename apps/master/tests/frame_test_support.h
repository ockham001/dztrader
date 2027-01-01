#ifndef DZTRADER_MASTER_TESTS_FRAME_TEST_SUPPORT_H_
#define DZTRADER_MASTER_TESTS_FRAME_TEST_SUPPORT_H_

/**
 * @file frame_test_support.h
 * @brief master 测试侧「帧是否含 instance_id」判定的唯一真相源。
 *
 * 依据《帧契约：general》§3「帧头类型登记（现状）」：生产代码无中央 instance_id
 * 映射表，各接收方注册帧监听时自行声明该帧是否含 instance_id；新增帧时写端与
 * 全部接收方必须一致登记。
 *
 * 测试侧同样只保留这一份判定：shm_manager_test.cpp 的 drain_all、
 * strategy_register_test.cpp 的 drain_all 与 smoke/smoke_test.cpp 的帧排空共用，
 * 避免三处列表各自维护后漂移（#1011 首次 closing 红的根因）。
 */

#include <dztrader/core/core_data_type.h>

namespace dztrader::test {

/// 帧 @p type 是否含 instance_id（ext-inst 帧头）。
///
/// 返回 false 的帧不含 instance_id（按 ext payload 解析）；其余帧返回 true
/// （按 ext-inst payload 解析）。
///
/// **新增无 instance_id 帧在此处登记**：把帧名加入下面的 false 列表，三处调用方
/// 自动同步。依据《帧契约：general》§3 义务：新增帧时写端与全部接收方必须一致
/// 登记。
inline bool frame_has_instance_id(dztrader::FrameType type) {
    switch (type) {
        case dztrader::FRAME_PRELOAD_EVENT_SHM:
        case dztrader::FRAME_UPDATE_SHM_EVENT_SUBSCRIBER:
        case dztrader::FRAME_SET_EVENT_SHM_CONFIG:
        case dztrader::FRAME_RTN_EVENT_SHM_CONFIG:
        case dztrader::FRAME_QUERY_FULL_SNAPSHOT:
        case dztrader::FRAME_NOTIFY_UI:
        case dztrader::FRAME_REQUEST_PROCESS_CONTROL:
        case dztrader::FRAME_RTN_PROCESS_STATUS:
        case dztrader::FRAME_SET_PROCESS_CONFIG:
        case dztrader::FRAME_RTN_PROCESS_CONFIG:
        case dztrader::FRAME_REQUEST_STRATEGY_REGISTER:
        case dztrader::FRAME_RTN_STRATEGY_REGISTER:
        case dztrader::FRAME_SET_STRATEGY_CONSOLE_CONFIG:
        case dztrader::FRAME_RTN_STRATEGY_CONSOLE_CONFIG:
        case dztrader::FRAME_RTN_LOGICAL_POSITIONS:
            return false;
        default:
            return true;
    }
}

}  // namespace dztrader::test

#endif  // DZTRADER_MASTER_TESTS_FRAME_TEST_SUPPORT_H_
