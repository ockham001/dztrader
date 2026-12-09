#ifndef DZTRADER_PLATFORM_NOTIFY_UI_H_
#define DZTRADER_PLATFORM_NOTIFY_UI_H_

#include <string>
#include <utility>

#include <dztrader/data_type.h>
#include <dztrader/shm/writer.h>

namespace dztrader::platform {

/// UI 通知发送器。绑定 source + writer，封装 DZ_FRAME_NOTIFY_UI 帧（无 instance_id，source 在
/// payload）。
///
/// 无状态（source/writer 除外），fire-and-forget：内部吞异常并 spdlog::error。
/// `error` / `warn` / `info` 三个便捷方法的 `popup` 默认值**统一为 false**（ADR 0080 决策 2）：
/// 所有通知都进消息中心（必达面），只有产生侧显式传 `popup=true` 才额外出常驻 toast
/// （可选增强面）。白名单由调用点显式声明：**首批** = 登录链失败 7 处与柜台「资金不足」类
/// 拒单（ADR 0080 决策 3）；此外既有 Accepted ADR / 合规验收强制要求常驻 toast 的站点
/// 保持显式 `popup=true`（sysmon 时钟 error 档 ADR 0047、td 合规预警 ADR 0070 + TZQX-0004、
/// 持久化首次失败 ADR 0042、跨网关重复账户 ADR 0056/契约 td-config §5）。其余一律 false。
class NotifyUi {
public:
    /// @param source 通知来源（进程名/策略 ID），填入 payload 的 source 字段
    /// @param writer 共享内存写入器
    NotifyUi(std::string source, shm::MultiWriter& writer)
        : source_(std::move(source)),
          writer_(writer) {}

    // 禁拷贝/移动：持有引用成员, 绑定后终身不变, 不应放入容器或按值传递
    NotifyUi(const NotifyUi&) = delete;
    NotifyUi& operator=(const NotifyUi&) = delete;
    NotifyUi(NotifyUi&&) = delete;
    NotifyUi& operator=(NotifyUi&&) = delete;
    ~NotifyUi() = default;

    /// 通用发送。popup 默认 false（只进消息中心，不出 toast）
    /// @param account_id 可选账户维度（契约 notify-ui 的可选 payload 字段）。非空时写入
    ///        payload，参与 dzweb 折叠指纹——不同账户的同类消息不被折叠成一条（ADR 0080
    ///        决策 7）。
    void notify(DzNotifyLevel level,
                std::string msg,
                bool popup = false,
                std::string account_id = {});

    /// 错误通知。popup 默认 false（只进消息中心）；仅 ADR 0080 白名单站点显式传 true。
    void error(std::string msg, bool popup = false, std::string account_id = {}) {
        notify(DZ_NOTIFY_ERROR, std::move(msg), popup, std::move(account_id));
    }
    /// 警告通知。popup 默认 false（只进消息中心）；仅 ADR 0080 白名单站点显式传 true。
    void warn(std::string msg, bool popup = false, std::string account_id = {}) {
        notify(DZ_NOTIFY_WARN, std::move(msg), popup, std::move(account_id));
    }
    /// 信息通知。popup 默认 false（只进消息中心）；仅 ADR 0080 白名单站点显式传 true。
    void info(std::string msg, bool popup = false, std::string account_id = {}) {
        notify(DZ_NOTIFY_INFO, std::move(msg), popup, std::move(account_id));
    }

private:
    std::string source_;
    shm::MultiWriter& writer_;
};

}  // namespace dztrader::platform

#endif  // DZTRADER_PLATFORM_NOTIFY_UI_H_
