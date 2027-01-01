#ifndef DZTRADER_WEBUI_FRAME_ROUTER_H_
#define DZTRADER_WEBUI_FRAME_ROUTER_H_

#include <drogon/drogon.h>
#include <dztrader/shm/frame_view.h>
#include <dztrader/shm/frame_codec.h>
#include <spdlog/spdlog.h>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace dztrader::webui {

class FrameRouter {
public:
    using Poster = std::function<void(std::function<void()>)>;
    using RawHandler = std::function<void(const shm::FrameView&)>;
    /// 只读帧观察者：每帧分发后收到帧类型（不接收 FrameView，避免跨线程悬垂）。
    using Observer = std::function<void(dztrader::FrameType)>;

    explicit FrameRouter(Poster poster = default_poster())
        : poster_(std::move(poster)) {}

    template <typename Payload>
    void register_json(dztrader::FrameType type,
                       bool has_instance_id,
                       std::function<void(const std::string& source, const Payload&)> h) {
        handlers_[type] = [this, has_instance_id, h = std::move(h)](const shm::FrameView& view) {
            // 第一层（监听线程）：decode，失败 WARN 丢帧
            try {
                if (has_instance_id) {
                    auto payload = shm::decode_ext_inst_json<Payload>(view);
                    auto source = std::string(view.ext_inst_id());
                    const int type = static_cast<int>(view.type());
                    poster_([h, source = std::move(source), payload = std::move(payload), type]() {
                        // 第二层（IO 线程）：handler，异常 ERROR 不扩散
                        try {
                            h(source, payload);
                        } catch (const std::exception& e) {
                            SPDLOG_ERROR("frame handler failed | type={} error=\"{}\"", type,
                                         e.what());
                        }
                    });
                } else {
                    auto payload = shm::decode_ext_json<Payload>(view);
                    poster_([h, payload = std::move(payload)]() {
                        try {
                            h("", payload);
                        } catch (const std::exception& e) {
                            SPDLOG_ERROR("frame handler failed | error=\"{}\"", e.what());
                        }
                    });
                }
            } catch (const std::exception& e) {
                SPDLOG_WARN("decode frame failed | type={} error=\"{}\"",
                            static_cast<int>(view.type()), e.what());
            }
        };
    }

    void register_raw(dztrader::FrameType type, RawHandler h) { handlers_[type] = std::move(h); }

    /// 追加只读帧观察者（不替换/不覆盖既有每帧唯一 handler）：handler 分发后按注册顺序
    /// 收到帧类型（监听线程）。仅追加只读触发信号（如 system_alerts 评估触发），需要异步
    /// 状态访问时自行经 `poster()` 投递到 IO 线程。须在事件监听启动前完成注册。
    void add_observer(Observer observer) { observers_.push_back(std::move(observer)); }

    /// 暴露 Poster（register_raw handler 内部投递到 IO 线程用）。
    /// register_json 内部 decode 后经同一 poster 投递；register_raw handler 在监听线程
    /// 同步执行，解析并拷贝字段后也应经此 poster 投递到 IO 线程，与 REST/WS 同线程串行。
    const Poster& poster() const { return poster_; }

    void dispatch(const shm::FrameView& view) {
        auto it = handlers_.find(view.type());
        if (it == handlers_.end()) {
            SPDLOG_DEBUG("unregistered frame type={}", static_cast<int>(view.type()));
        } else {
            it->second(view);
        }
        for (const auto& observer : observers_) {
            observer(view.type());
        }
    }

    // ===== 线程语义（关键约定）=====
    // dispatch 在 EventMonitor 监听线程执行：
    // - register_json 的 handler：decode 在监听线程（FrameView 有效期内），handler 投递到
    //   IO 线程（getIOLoop(0)）执行（值拷贝，安全）；与 REST/WS 连接回调同线程串行，
    //   领域服务写镜像/广播与 sessions_ 访问天然无竞争
    // - register_raw 的 handler：在监听线程**同步执行**（FrameView 有效）；
    //   若 handler 需要异步（如调用 drogon API），必须自行投递且只捕获已拷贝的数据
    //   （string 值等），**严禁捕获 FrameView 引用**（投递后 SHM 写入位置移动，指针失效）。
    //   ControlDomainService 已按此约定实现（方法内部投递到 IO 循环）。

private:
    static Poster default_poster() {
        return [](std::function<void()> f) {
            // 投递到 IO 循环：与 REST/WS 连接回调同线程，领域服务写镜像/广播与
            // sessions_ 访问天然串行（drogon getLoop() 是独立主循环，不承接连接，
            // 投那里会与 IO 线程构成数据竞争——E1 修复）
            auto* io_loop = drogon::app().getIOLoop(0);
            if (io_loop != nullptr) {
                io_loop->queueInLoop(std::move(f));
            } else {
                // 启动窗口（run() 前 IO 循环未建）：兜底投主循环。
                // 该窗口无任何连接，REST/WS 不存在，共享状态访问仍单线程安全
                drogon::app().getLoop()->queueInLoop(std::move(f));
            }
        };
    }

    std::unordered_map<dztrader::FrameType, std::function<void(const shm::FrameView&)>> handlers_;
    std::vector<Observer> observers_;
    Poster poster_;
};

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_FRAME_ROUTER_H_
