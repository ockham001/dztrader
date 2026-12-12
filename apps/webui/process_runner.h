#ifndef DZTRADER_WEBUI_PROCESS_RUNNER_H_
#define DZTRADER_WEBUI_PROCESS_RUNNER_H_

/**
 * @file process_runner.h
 * @brief 外部命令执行器：专用工作线程跑子进程，结果投递回 IO 线程（#816）。
 *
 * 为什么单独成类：dzweb 是 drogon 单 IO 线程全同步模型，任何阻塞调用都会冻住整个
 * Web 界面；取数类外部命令是分钟级的，必须在专用线程执行、把结果投递回 IO 线程。
 * 本类是导入功能（#821）的前置能力，自身不含任何导入语义（不做作业队列 / 状态机 /
 * 批次语义，那是 #818 / #820 的事）。
 *
 * 线程模型：
 * - **调用线程（IO 线程）**只做 submit() / cancel()，两者立即返回，绝不等待子进程；
 * - **专用工作线程**持有 boost::asio::io_context，异步启动 / 读取 / 等待子进程，多个
 *   命令并发在同一线程上多路复用（不起线程池）；
 * - 正常完成时回调经构造注入的 IoPoster 投递回 IO 线程；stop() 收尾路径的回调在工作
 *   线程同步执行（此时 IO 循环已不可用，见 stop() 注释）。
 *
 * 与 master 的 `ChildProcess`（apps/master/child_process.cpp）的关系：两者都基于
 * boost::process::v2，但语义不同——ChildProcess 托管的是「常驻子进程」的生命周期
 * （ProcessEntry / 重启策略 / 日志转发），本类做的是「一次性命令的请求 / 响应」。
 * 不复用后者：它的输入类型与状态机绑死了常驻进程语义。
 *
 * @note argv 原样交给操作系统（argv 数组直传，**不经 shell 拼接**），因此不存在引号 /
 *       注入解析。argv[0] 含目录分隔符时按路径处理（相对路径相对 working_dir / 本进程
 *       当前目录）；裸命令名走 dzcore `env::find_executable` 的 PATH / PATHEXT 解析
 *       （与 master 用同一个查找实现，不另写第二套）。
 */

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace dztrader::webui {

/// 一次性外部命令执行器（专用线程 + 结果投递回 IO 线程）。
class ProcessRunner {
public:
    /// 一次命令请求。
    struct Request {
        /// 命令与参数（argv[0] = 可执行文件路径）。原样交给 OS，不经 shell。
        std::vector<std::string> argv;
        /// 子进程工作目录；空 = 继承 dzweb 当前工作目录。
        std::filesystem::path working_dir;
        /// 超时；到期后强制终止并回 `Status::TimedOut`。<= 0 表示不设超时。
        /// @note 默认 30s 适合短命令；分钟级命令（如 #821 的提供商取数）必须显式调大。
        std::chrono::milliseconds timeout{30'000};
        /// stdout / stderr 各自保留的字节上限；超出部分丢弃（读取继续，避免子进程
        /// 写满管道阻塞）并置对应的 `*_truncated`。0 表示不保留任何输出。
        std::size_t max_output_bytes{64 * 1024};
    };

    /// 一次命令结果（回调参数，按值移交）。
    struct Result {
        enum class Status {
            Completed,    ///< 进程正常退出；exit_code 可能非 0（= 命令执行失败）
            TimedOut,     ///< 超时，进程已被终止
            Canceled,     ///< 被 cancel() 或 stop() 终止（未正常跑完）
            StartFailed,  ///< 命令不存在 / 不可执行 / 创建进程失败（进程未跑起来）
            WaitFailed,   ///< 进程已启动，但 OS 取回退出码失败
        };

        /// 仅 `Status::StartFailed` 时有意义：区分「找不到命令」与「找到但不可执行」。
        enum class StartError {
            None,
            NotFound,       ///< 命令不存在（POSIX ENOENT / Windows ERROR_FILE_NOT_FOUND 等）
            NotExecutable,  ///< 命令存在但不可执行（EACCES / EPERM / ENOEXEC / 非法 PE 等）
            Other,          ///< 其它启动失败（如 argv 为空）
        };

        Status status = Status::StartFailed;
        /// 仅 `Status::Completed` 时有意义（进程退出码）。
        int exit_code = -1;
        /// 仅 `Status::StartFailed` 时有意义。
        StartError start_error = StartError::None;
        /// 平台错误原文（StartFailed / WaitFailed；来自 OS，可能首字母大写、带句号）；
        /// 正常路径为空。
        std::string error_message;
        /// 有界输出（各自 <= Request::max_output_bytes）。
        std::string stdout_data;
        std::string stderr_data;
        bool stdout_truncated = false;
        bool stderr_truncated = false;
        /// 启动成功时的子进程号；未启动为 0。
        std::uint64_t pid = 0;
    };

    /// 完成回调。正常路径经 IoPoster 投递到 IO 线程执行；stop() 收尾路径同步执行。
    /// @note 每个 submit **至多**调用一次：submit 返回 0（已停止）不调用；stop() 之前
    ///       已正常完成、已投递但 IO 循环随即停止的回调也不会再执行（见 stop()）。
    using Completion = std::function<void(Result)>;

    /// 投递到 IO 线程的执行器。生产 = `drogon::app().getIOLoop(0)->queueInLoop`（与
    /// FrameRouter / EventPreloader 同款）；测试用同语义的单线程任务队列。必须线程安全。
    using IoPoster = std::function<void(std::function<void()>)>;

    /// @param poster 投递到 IO 线程的执行器（非空；为空抛 std::invalid_argument）
    explicit ProcessRunner(IoPoster poster);

    /// 等价于 stop()（保证工作线程已 join）。
    /// @note 不得在完成回调里销毁本对象（关停回调跑在专用线程上，无法 join 自身）。
    ~ProcessRunner();

    ProcessRunner(const ProcessRunner&) = delete;
    ProcessRunner& operator=(const ProcessRunner&) = delete;

    /// 提交一个命令。线程安全，立即返回。
    /// @return 任务 id（> 0）；runner 已停止时返回 0（不会调用 completion）。
    std::uint64_t submit(Request request, Completion completion);

    /// 取消在途命令（排队中或运行中）。线程安全，立即返回。
    /// @return true = 该 id 在途、取消请求已受理；false = 未知 id 或已结束。
    ///         最终结果以 `Result::status == Canceled` 为准（若取消前已正常结束则不成立）。
    bool cancel(std::uint64_t job_id);

    /// 停止：拒绝新提交、终止所有在途命令、join 专用线程。幂等，可从任意线程调用
    /// （工作线程自身除外）。收尾期间完成回调转为同步交付（在工作线程执行、stop()
    /// 返回前全部交付完毕），状态为 `Canceled`；此后不再投递新回调。
    /// @note 在 stop() 调用**之前**已正常完成、已投递到 IO 循环的回调不在本保证内——
    ///       关停时 IO 循环已停，无人消费（这些命令已不在途，无进程需要收尾）。
    void stop();

    /// 是否仍在接收任务（stop() 前为 true）。
    bool running() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace dztrader::webui

#endif  // DZTRADER_WEBUI_PROCESS_RUNNER_H_
