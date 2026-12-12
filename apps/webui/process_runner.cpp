// 平台头顺序（docs/agents/build-appendix.md「Windows 编译陷阱」）：boost/process 的
// Windows 头会引入 <windows.h>，而 asio 的网络头要求 winsock2 先到；这里沿用
// libs/core/src/env.cpp 的写法，在一切头文件之前先拉 winsock2。
#ifdef _WIN32
#include <winsock2.h>
#endif

#include "process_runner.h"

#include <dztrader/core/env.h>

#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/readable_pipe.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/process/v2/default_launcher.hpp>
#include <boost/process/v2/process.hpp>
#include <boost/process/v2/start_dir.hpp>
#include <boost/process/v2/stdio.hpp>
#ifdef _WIN32
#include <boost/process/v2/windows/creation_flags.hpp>
#endif
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <exception>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace dztrader::webui {

namespace {

namespace process_v2 = boost::process::v2;

/// 单次管道读取块大小（stdout / stderr 各一块，与保留上限无关）
constexpr std::size_t kReadChunkBytes = 4096;

/// std::filesystem::path → boost::process 的 filesystem::path。
/// 本仓未定义 BOOST_PROCESS_USE_STD_FS，v2 的 filesystem 是 boost::filesystem
/// （与 apps/master/child_process.cpp 的转换口径一致）。
boost::filesystem::path to_boost_path(const std::filesystem::path& path) {
    return boost::filesystem::path(path.native());
}

/// 启动失败分类。boost::process v2 把失败原因放进 system_category 的 error_code：
/// POSIX 侧 value 即子进程 execve 回传的 errno，Windows 侧即 CreateProcess 的
/// GetLastError——因此两个平台都能按原始错误码区分「找不到」与「不可执行」。
ProcessRunner::Result::StartError classify_start_error(const boost::system::error_code& ec) {
    using StartError = ProcessRunner::Result::StartError;
#ifdef _WIN32
    switch (ec.value()) {
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
            return StartError::NotFound;
        case ERROR_ACCESS_DENIED:
        case ERROR_BAD_EXE_FORMAT:
            return StartError::NotExecutable;
        default:
            return StartError::Other;
    }
#else
    switch (ec.value()) {
        case ENOENT:
            return StartError::NotFound;
        case EACCES:
        case EPERM:
        case ENOEXEC:
            return StartError::NotExecutable;
        default:
            return StartError::Other;
    }
#endif
}

/// 管道读到「对端已关闭」：POSIX 是 eof；Windows 命名管道对端关闭得 broken_pipe，
/// 读到文件尾（ERROR_HANDLE_EOF）映射为 eof；主动 close 取消得 operation_aborted。
/// 三者都属正常收尾（必须用 asio 错误枚举比较，misc_category 不是 system_category）。
bool is_pipe_eof(const boost::system::error_code& ec) {
    return ec == boost::asio::error::eof || ec == boost::asio::error::broken_pipe ||
           ec == boost::asio::error::operation_aborted;
}

}  // namespace

// ============================================================
// 实现：专用工作线程 + 每任务异步状态机
// ============================================================
struct ProcessRunner::Impl {
    struct Job {
        std::uint64_t id = 0;
        std::chrono::milliseconds timeout{0};
        std::size_t max_output_bytes = 0;
        Completion completion;
        Result result;
        std::unique_ptr<process_v2::process> process;
        std::unique_ptr<boost::asio::readable_pipe> stdout_pipe;
        std::unique_ptr<boost::asio::readable_pipe> stderr_pipe;
        std::unique_ptr<boost::asio::steady_timer> timeout_timer;
        std::array<char, kReadChunkBytes> stdout_chunk{};
        std::array<char, kReadChunkBytes> stderr_chunk{};
        bool process_done = false;
        bool stdout_done = false;
        bool stderr_done = false;
        bool finished = false;
    };

    explicit Impl(IoPoster poster)
        : poster_(std::move(poster)),
          work_(ioc_.get_executor()) {
        if (!poster_) {
            throw std::invalid_argument("process runner requires a non-empty io poster");
        }
        worker_ = std::thread([this]() { ioc_.run(); });
    }

    ~Impl() {
        if (!worker_.joinable()) {
            return;
        }
        if (std::this_thread::get_id() == worker_.get_id()) {
            // 只可能出现在「完成回调里销毁 runner」这种误用上：无法 join 自身，detach 后
            // 继续析构会让工作线程持有悬空 this（UB）。显式终止进程比静默 UB 可诊断。
            SPDLOG_CRITICAL("process runner destroyed on its own worker thread | action=terminate");
            std::terminate();
        }
        stop();
    }

    std::uint64_t submit(Request request, Completion completion);
    bool cancel(std::uint64_t job_id);
    void stop();
    bool running() const { return accepting_.load(std::memory_order_acquire); }

    void start_job(std::uint64_t id, Request request, Completion completion);
    void launch(std::uint64_t id, const std::filesystem::path& exe_path, const Request& request);
    void on_process_exit(std::uint64_t id, const boost::system::error_code& ec, int exit_code);
    void on_pipe_read(std::uint64_t id,
                      bool is_stdout,
                      const boost::system::error_code& ec,
                      std::size_t bytes);
    void on_timeout(std::uint64_t id);
    void cancel_on_worker(std::uint64_t job_id);
    void terminate_job(Job& job);
    void maybe_finish(std::uint64_t id);
    void finish(std::uint64_t job_id);
    void begin_shutdown();
    void drop_live_id(std::uint64_t job_id);

    IoPoster poster_;
    boost::asio::io_context ioc_;
    boost::asio::executor_work_guard<boost::asio::io_context::executor_type> work_;
    std::thread worker_;
    std::atomic<std::uint64_t> next_id_{1};
    std::atomic<bool> accepting_{true};
    std::atomic<bool> stopping_{false};

    /// 在途任务（含已提交、工作线程尚未 start 的）：仅工作线程访问。
    std::unordered_map<std::uint64_t, std::unique_ptr<Job>> jobs_;

    /// 仍可能在途的 id 集合：跨线程查询用（cancel），与 jobs_ 同进同出。
    std::mutex live_mutex_;
    std::unordered_set<std::uint64_t> live_ids_;

    /// submit 与 stop 的互斥：保证「接受提交」与「投递关停」在 io_context 队列里的顺序
    /// 不会倒置（倒置会让 start_job 在关停之后才入队，既不起进程也永远不会被 finish）。
    std::mutex accept_mutex_;
    std::mutex join_mutex_;
};

std::uint64_t ProcessRunner::Impl::submit(Request request, Completion completion) {
    std::lock_guard<std::mutex> accept_lock(accept_mutex_);
    if (!accepting_.load(std::memory_order_acquire)) {
        return 0;
    }
    const std::uint64_t id = next_id_.fetch_add(1, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> live_lock(live_mutex_);
        live_ids_.insert(id);
    }
    boost::asio::post(ioc_, [this, id, request = std::move(request),
                             completion = std::move(completion)]() mutable {
        start_job(id, std::move(request), std::move(completion));
    });
    return id;
}

bool ProcessRunner::Impl::cancel(std::uint64_t job_id) {
    {
        std::lock_guard<std::mutex> live_lock(live_mutex_);
        if (live_ids_.find(job_id) == live_ids_.end()) {
            return false;
        }
    }
    boost::asio::post(ioc_, [this, job_id]() { cancel_on_worker(job_id); });
    return true;
}

void ProcessRunner::Impl::stop() {
    {
        std::lock_guard<std::mutex> accept_lock(accept_mutex_);
        accepting_.store(false, std::memory_order_release);
        if (!stopping_.exchange(true, std::memory_order_acq_rel)) {
            boost::asio::post(ioc_, [this]() { begin_shutdown(); });
        }
    }
    // join 只能有一个线程做：第二个调用者阻塞在 join_mutex_ 上，拿锁后 joinable 已为 false。
    std::lock_guard<std::mutex> join_lock(join_mutex_);
    if (worker_.joinable() && std::this_thread::get_id() != worker_.get_id()) {
        worker_.join();
    }
}

void ProcessRunner::Impl::drop_live_id(std::uint64_t job_id) {
    std::lock_guard<std::mutex> live_lock(live_mutex_);
    live_ids_.erase(job_id);
}

void ProcessRunner::Impl::start_job(std::uint64_t id, Request request, Completion completion) {
    auto job = std::make_unique<Job>();
    job->id = id;
    job->timeout = request.timeout;
    job->max_output_bytes = request.max_output_bytes;
    job->completion = std::move(completion);
    job->result.status = Result::Status::Completed;

    if (stopping_.load(std::memory_order_acquire)) {
        // 排队期间已进入关停：不再启动进程，按取消收尾（finish 走关停交付路径）。
        job->result.status = Result::Status::Canceled;
        jobs_.emplace(id, std::move(job));
        finish(id);
        return;
    }
    if (request.argv.empty()) {
        job->result.status = Result::Status::StartFailed;
        job->result.start_error = Result::StartError::Other;
        job->result.error_message = "empty argv";
        jobs_.emplace(id, std::move(job));
        finish(id);
        return;
    }

    std::filesystem::path exe_path(request.argv[0]);
    if (!exe_path.has_parent_path()) {
        // 裸命令名：复用 dzcore 的跨平台 PATH / PATHEXT 查找，不做第二套实现。
        // boost::process v2 的 launcher 直接 execve / CreateProcess，没有 PATH 搜索。
        const auto resolved = dztrader::env::find_executable(request.argv[0]);
        if (!resolved.has_value()) {
            job->result.status = Result::Status::StartFailed;
            job->result.start_error = Result::StartError::NotFound;
            job->result.error_message = "executable not found in path";
            jobs_.emplace(id, std::move(job));
            finish(id);
            return;
        }
        exe_path = *resolved;
    }

    jobs_.emplace(id, std::move(job));
    launch(id, exe_path, request);
}

void ProcessRunner::Impl::launch(std::uint64_t id,
                                 const std::filesystem::path& exe_path,
                                 const Request& request) {
    auto it = jobs_.find(id);
    if (it == jobs_.end()) {
        return;
    }
    Job& job = *it->second;

    job.stdout_pipe = std::make_unique<boost::asio::readable_pipe>(ioc_);
    job.stderr_pipe = std::make_unique<boost::asio::readable_pipe>(ioc_);
    job.timeout_timer = std::make_unique<boost::asio::steady_timer>(ioc_);

    // args 不含 argv[0]：v2 的 launcher 会把 executable 自身作为 argv[0] 填入命令行。
    std::vector<std::string> args(request.argv.begin() + 1, request.argv.end());
    const boost::filesystem::path exe = to_boost_path(exe_path);
    // 注意：v2 的 initializer 用 SFINAE 探测非 const 的 on_setup/on_exec_setup，把它声明成
    // const 会**静默失效**（编译通过、但 stdout/stderr 仍继承父进程、CREATE_NO_WINDOW 不生效）。
    auto stdio = process_v2::process_stdio{nullptr, *job.stdout_pipe, *job.stderr_pipe};

    boost::system::error_code ec;
    process_v2::default_process_launcher launcher;
    std::optional<process_v2::process> launched;
#ifdef _WIN32
    // CREATE_NO_WINDOW：dzweb 是控制台程序，但外部命令绝不能替用户弹出控制台窗口。
    auto no_window = process_v2::windows::process_creation_flags<CREATE_NO_WINDOW>{};
    if (request.working_dir.empty()) {
        launched.emplace(launcher(ioc_.get_executor(), ec, exe, args, stdio, no_window));
    } else {
        launched.emplace(
            launcher(ioc_.get_executor(), ec, exe, args, stdio, no_window,
                     process_v2::process_start_dir(to_boost_path(request.working_dir))));
    }
#else
    if (request.working_dir.empty()) {
        launched.emplace(launcher(ioc_.get_executor(), ec, exe, args, stdio));
    } else {
        launched.emplace(
            launcher(ioc_.get_executor(), ec, exe, args, stdio,
                     process_v2::process_start_dir(to_boost_path(request.working_dir))));
    }
#endif

    if (ec) {
        job.result.status = Result::Status::StartFailed;
        job.result.start_error = classify_start_error(ec);
        job.result.error_message = ec.message();
        SPDLOG_WARN("external command start failed | argv0=\"{}\" error=\"{}\"", request.argv[0],
                    ec.message());
        finish(id);
        return;
    }

    job.process = std::make_unique<process_v2::process>(std::move(*launched));
    job.result.pid = static_cast<std::uint64_t>(job.process->id());
    SPDLOG_INFO("external command started | pid={} argv0=\"{}\"", job.result.pid, request.argv[0]);

    job.process->async_wait([this, id](const boost::system::error_code& wait_ec, int exit_code) {
        on_process_exit(id, wait_ec, exit_code);
    });
    job.stdout_pipe->async_read_some(
        boost::asio::buffer(job.stdout_chunk),
        [this, id](const boost::system::error_code& read_ec, std::size_t bytes) {
            on_pipe_read(id, true, read_ec, bytes);
        });
    job.stderr_pipe->async_read_some(
        boost::asio::buffer(job.stderr_chunk),
        [this, id](const boost::system::error_code& read_ec, std::size_t bytes) {
            on_pipe_read(id, false, read_ec, bytes);
        });
    if (job.timeout > std::chrono::milliseconds::zero()) {
        job.timeout_timer->expires_after(job.timeout);
        job.timeout_timer->async_wait([this, id](const boost::system::error_code& timer_ec) {
            if (timer_ec) {
                return;
            }
            on_timeout(id);
        });
    }
}

void ProcessRunner::Impl::on_process_exit(std::uint64_t id,
                                          const boost::system::error_code& ec,
                                          int exit_code) {
    auto it = jobs_.find(id);
    if (it == jobs_.end()) {
        return;
    }
    Job& job = *it->second;
    job.process_done = true;
    if (ec) {
        // terminate()（POSIX 阻塞 waitpid 回收）之后这里会以 ECHILD 收尾，属预期路径：
        // 只在结果仍为 Completed 时标记真正意外的等待失败。
        if (job.result.status == Result::Status::Completed) {
            job.result.status = Result::Status::WaitFailed;
            job.result.error_message = ec.message();
            SPDLOG_WARN("external command wait failed | pid={} error=\"{}\"", job.result.pid,
                        ec.message());
        }
    } else {
        job.result.exit_code = exit_code;
        if (job.result.status == Result::Status::Completed && exit_code != 0) {
            SPDLOG_WARN("external command exited nonzero | pid={} exit_code={}", job.result.pid,
                        exit_code);
        }
    }
    maybe_finish(id);
}

void ProcessRunner::Impl::on_pipe_read(std::uint64_t id,
                                       bool is_stdout,
                                       const boost::system::error_code& ec,
                                       std::size_t bytes) {
    auto it = jobs_.find(id);
    if (it == jobs_.end()) {
        return;
    }
    Job& job = *it->second;
    const auto& chunk = is_stdout ? job.stdout_chunk : job.stderr_chunk;
    auto& data = is_stdout ? job.result.stdout_data : job.result.stderr_data;
    bool& truncated = is_stdout ? job.result.stdout_truncated : job.result.stderr_truncated;

    if (bytes > 0) {
        // 有界保留：超出上限的部分丢弃，但读取继续（否则子进程写满管道会永久阻塞）。
        const std::size_t remaining =
            job.max_output_bytes > data.size() ? job.max_output_bytes - data.size() : 0;
        const std::size_t take = std::min(remaining, bytes);
        data.append(chunk.data(), take);
        if (take < bytes) {
            truncated = true;
        }
    }

    if (ec) {
        if (!is_pipe_eof(ec)) {
            SPDLOG_WARN("external command pipe read failed | pid={} stream={} error=\"{}\"",
                        job.result.pid, is_stdout ? "stdout" : "stderr", ec.message());
        }
        bool& done = is_stdout ? job.stdout_done : job.stderr_done;
        done = true;
        maybe_finish(id);
        return;
    }

    auto& pipe = is_stdout ? *job.stdout_pipe : *job.stderr_pipe;
    auto& next_chunk = is_stdout ? job.stdout_chunk : job.stderr_chunk;
    pipe.async_read_some(
        boost::asio::buffer(next_chunk),
        [this, id, is_stdout](const boost::system::error_code& read_ec, std::size_t read_bytes) {
            on_pipe_read(id, is_stdout, read_ec, read_bytes);
        });
}

void ProcessRunner::Impl::on_timeout(std::uint64_t id) {
    auto it = jobs_.find(id);
    if (it == jobs_.end()) {
        return;
    }
    Job& job = *it->second;
    if (job.finished || job.process_done) {
        return;
    }
    job.result.status = Result::Status::TimedOut;
    SPDLOG_WARN("external command timed out, terminating | pid={} timeout_ms={}", job.result.pid,
                job.timeout.count());
    terminate_job(job);
}

void ProcessRunner::Impl::cancel_on_worker(std::uint64_t job_id) {
    auto it = jobs_.find(job_id);
    if (it == jobs_.end()) {
        return;
    }
    Job& job = *it->second;
    // 进程已退出：按正常结果收尾，不把「取消到达前已结束」改写成 Canceled。
    if (job.finished || job.process_done) {
        return;
    }
    job.result.status = Result::Status::Canceled;
    SPDLOG_INFO("external command canceled | pid={}", job.result.pid);
    terminate_job(job);
}

void ProcessRunner::Impl::terminate_job(Job& job) {
    if (job.timeout_timer) {
        job.timeout_timer->cancel();
    }
    if (job.process) {
        boost::system::error_code ec;
        job.process->terminate(ec);
        if (ec) {
            SPDLOG_WARN("external command terminate failed | pid={} error=\"{}\"", job.result.pid,
                        ec.message());
        }
    }
    // 主动关闭读端：保证子进程被终止后读回调一定收尾（不会被继承了管道的孙进程拖住）。
    for (auto* pipe : {job.stdout_pipe.get(), job.stderr_pipe.get()}) {
        if (pipe == nullptr) {
            continue;
        }
        boost::system::error_code ec;
        pipe->close(ec);
    }
}

void ProcessRunner::Impl::maybe_finish(std::uint64_t id) {
    auto it = jobs_.find(id);
    if (it == jobs_.end()) {
        return;
    }
    const Job& job = *it->second;
    if (!job.process_done || !job.stdout_done || !job.stderr_done) {
        return;
    }
    finish(id);
}

void ProcessRunner::Impl::finish(std::uint64_t job_id) {
    auto it = jobs_.find(job_id);
    if (it == jobs_.end()) {
        return;
    }
    Job& job = *it->second;
    if (job.finished) {
        return;
    }
    job.finished = true;

    auto result = std::move(job.result);
    auto completion = std::move(job.completion);
    jobs_.erase(it);
    drop_live_id(job_id);
    if (!completion) {
        return;
    }

    if (stopping_.load(std::memory_order_acquire)) {
        // 关停路径：IO 循环已不可用（main 在 app.run() 返回后才 stop），在交付线程直接执行，
        // 全部回调都保证在 stop() 返回前完成。
        try {
            completion(std::move(result));
        } catch (const std::exception& e) {
            SPDLOG_WARN("process completion handler failed | error=\"{}\"", e.what());
        }
        return;
    }
    poster_([completion = std::move(completion), result = std::move(result)]() mutable {
        try {
            completion(std::move(result));
        } catch (const std::exception& e) {
            SPDLOG_WARN("process completion handler failed | error=\"{}\"", e.what());
        }
    });
}

void ProcessRunner::Impl::begin_shutdown() {
    // 收集 id 再逐个终止：terminate/close 触发的回调可能在本轮事件处理中收尾并 erase 任务。
    std::vector<std::uint64_t> ids;
    ids.reserve(jobs_.size());
    for (const auto& entry : jobs_) {
        ids.push_back(entry.first);
    }
    for (const std::uint64_t id : ids) {
        auto it = jobs_.find(id);
        if (it == jobs_.end()) {
            continue;
        }
        Job& job = *it->second;
        if (job.finished) {
            continue;
        }
        if (job.result.status == Result::Status::Completed) {
            job.result.status = Result::Status::Canceled;
        }
        terminate_job(job);
    }
    // 释放 work guard：所有挂起操作的回调跑完后 ioc_.run() 自然返回，stop() 的 join 拿到结果。
    work_.reset();
}

// ============================================================
// ProcessRunner 公共面
// ============================================================
ProcessRunner::ProcessRunner(IoPoster poster)
    : impl_(std::make_unique<Impl>(std::move(poster))) {}

ProcessRunner::~ProcessRunner() {
    if (impl_) {
        impl_->stop();
    }
}

std::uint64_t ProcessRunner::submit(Request request, Completion completion) {
    return impl_->submit(std::move(request), std::move(completion));
}

bool ProcessRunner::cancel(std::uint64_t job_id) { return impl_->cancel(job_id); }

void ProcessRunner::stop() { impl_->stop(); }

bool ProcessRunner::running() const { return impl_->running(); }

}  // namespace dztrader::webui
