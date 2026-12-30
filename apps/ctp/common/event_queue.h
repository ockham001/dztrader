#ifndef DZTRADER_CTP_COMMON_EVENT_QUEUE_H_
#define DZTRADER_CTP_COMMON_EVENT_QUEUE_H_

// 泛型事件队列: 包装 lock-free 队列 + 信号量唤醒.
// 事件类型与载荷由各事件族 (MdEvent / TdEvent) 自行定义; common 只保留队列语义,
// 不包含 CTP 头、Field 或释放逻辑.

#include <cstdint>
#include <format>
#include <stdexcept>

#include <magic_enum/magic_enum.hpp>

#include <dztrader/shm/named_semaphore.h>

namespace dztrader::ctp {

/// 事件队列: 包装 lock-free 队列 + 信号量唤醒。
/// SPI 线程 push (生产者), 主线程 pop (消费者)。
/// 信号量由调用方传入 (非拥有), master 的 notify_subscribers 与 SPI 线程的 push
/// 共用同一个信号量, 主线程 wait 它即可同时响应事件通道帧和 SPI 事件。
template <typename EventT, typename QueueImpl>
class EventQueue {
public:
    using EventType = decltype(EventT::type);

    /// 构造事件队列。
    /// @param sem 外部拥有的信号量, 用于唤醒主线程 (非拥有, 不负责释放)
    /// @param size 队列容量
    EventQueue(shm::NamedSemaphore* sem, uint64_t size)
        : sem_(sem),
          queue_(size) {}

    /// 入队事件并通知信号量。
    /// @param type 事件类型
    /// @param data 事件数据指针 (允许 nullptr), 所有权转移给队列
    /// @throws std::runtime_error 队列满时抛出 (data 已释放)。
    template <typename T>
    void push(EventType type, T* data) {
        // 可以接受data是nullptr
        if (!queue_.push({.data = data, .type = type})) {
            delete data;  // NOLINT
            throw std::runtime_error(
                std::format("event queue push failed, type={}", magic_enum::enum_name(type)));
        }
        static_assert(noexcept(sem_->notify()));
        sem_->notify();
    }

    /// 阻塞等待信号量唤醒
    void wait() noexcept {
        static_assert(noexcept(sem_->wait()));
        sem_->wait();
    }

    /// 等待信号量唤醒, 支持超时
    /// @return true 被唤醒, false 超时
    bool wait_for(uint32_t timeout_ms) noexcept {
        static_assert(noexcept(sem_->wait_for(timeout_ms)));
        return sem_->wait_for(timeout_ms);
    }

    /// 非阻塞出队
    /// @return true 成功, false 队列空
    bool pop(EventT& event) { return queue_.pop(event); }

private:
    shm::NamedSemaphore* sem_;
    QueueImpl queue_;
};

}  // namespace dztrader::ctp

#endif  // DZTRADER_CTP_COMMON_EVENT_QUEUE_H_
