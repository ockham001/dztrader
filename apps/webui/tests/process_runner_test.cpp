/**
 * @file process_runner_test.cpp
 * @brief ProcessRunner 集成测试（#816）：真实外部进程 + 结果投递回 IO 线程。
 *
 * 测试策略：
 * - 子进程一律用**测试辅助可执行文件** `dzweb_process_runner_test_child`（与测试二进制
 *   同目录），不用系统命令——sleep / echo / cat 在 Linux 与 Windows 上的名字、输出、
 *   退出码都不同，helper 才能让同一组断言在两平台成立；
 * - 「结果投递回 IO 线程」用与生产同语义的固定 IO 线程 + 任务队列验证（生产 poster 是
 *   `drogon::app().getIOLoop(0)->queueInLoop`；不用真 `trantor::EventLoop` 的原因见
 *   TestIoLoop 注释）；
 * - 超时 / 取消 / 关停的「进程真的被终止」用 helper 的 end-marker 作可观察副作用：
 *   被杀的进程不会写 marker，若只是「回调报告超时但进程还在跑」，marker 会在随后出现。
 */

#include "process_runner.h"

#include <dztrader/core/this_process.h>

#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <deque>
#include <thread>
#include <utility>
#include <vector>

#include "test_temp_dir.h"

namespace dztrader::webui {
namespace {

#ifdef _WIN32
constexpr const char* kChildExeName = "dzweb_process_runner_test_child.exe";
#else
constexpr const char* kChildExeName = "dzweb_process_runner_test_child";
#endif

/// 测试用「IO 线程」：固定线程 + 任务队列（语义等价于生产 `drogon::app().getIOLoop(0)`
/// 的 `queueInLoop`：任务在固定线程串行执行；循环停止后投递不再兑现）。
///
/// 为什么不用真的 `trantor::EventLoop`：本测试二进制链接了 dzweb_obj（→ Drogon），而
/// Drogon 的静态初始化（`_GLOBAL__sub_I_HttpAppFrameworkImpl.cc`）已经在主线程构造了
/// 一个 EventLoop；trantor 一个线程只允许一个 EventLoop（EventLoop.cc:84
/// "There is already an EventLoop in this thread"），测试主线程再构造会 FATAL 退出
/// （实测：12 用例全部在 0.01s 内因此失败）。任务队列模型足以验证本类对 poster 的契约：
/// 立即投递、不阻塞、在指定线程执行、命令执行期间仍能处理其它任务。
class TestIoLoop {
public:
    TestIoLoop()
        : thread_([this]() { run(); }) {}
    ~TestIoLoop() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable()) {
            thread_.join();
        }
    }
    TestIoLoop(const TestIoLoop&) = delete;
    TestIoLoop& operator=(const TestIoLoop&) = delete;

    ProcessRunner::IoPoster poster() {
        return [this](std::function<void()> task) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (stop_) {
                    return;  // 与生产同语义：循环已停，投递不兑现（关停路径已改为同步交付）
                }
                pending_.push_back(std::move(task));
            }
            cv_.notify_one();
        };
    }

    /// 从任意线程投递一个任务到 IO 线程（不经过 ProcessRunner）。
    void post(std::function<void()> task) { poster()(std::move(task)); }

    bool is_loop_thread() const { return std::this_thread::get_id() == thread_.get_id(); }

private:
    void run() {
        for (;;) {
            std::function<void()> task;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [this]() { return stop_ || !pending_.empty(); });
                if (pending_.empty()) {
                    if (stop_) {
                        return;
                    }
                    continue;
                }
                task = std::move(pending_.front());
                pending_.pop_front();
            }
            task();
        }
    }

    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> pending_;
    bool stop_ = false;
    std::thread thread_;
};

/// 完成回调的收集器：记录结果与「回调是否跑在 IO 线程」。
class CompletionLog {
public:
    void push(ProcessRunner::Result result, bool on_loop_thread) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            results_.push_back(std::move(result));
            on_loop_thread_.push_back(on_loop_thread);
        }
        cv_.notify_all();
    }

    bool wait_for_size(std::size_t count, std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(mutex_);
        return cv_.wait_for(lock, timeout, [&]() { return results_.size() >= count; });
    }

    std::size_t size() {
        std::lock_guard<std::mutex> lock(mutex_);
        return results_.size();
    }

    ProcessRunner::Result result_at(std::size_t index) {
        std::lock_guard<std::mutex> lock(mutex_);
        return results_.at(index);
    }

    bool loop_thread_at(std::size_t index) {
        std::lock_guard<std::mutex> lock(mutex_);
        return on_loop_thread_.at(index);
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    std::vector<ProcessRunner::Result> results_;
    std::vector<bool> on_loop_thread_;
};

/// 提交命令并把完成结果收集到 `log`（记录回调所在线程）。
std::uint64_t submit(ProcessRunner& runner,
                     TestIoLoop& loop,
                     CompletionLog& log,
                     ProcessRunner::Request request) {
    return runner.submit(std::move(request), [&loop, &log](ProcessRunner::Result result) {
        log.push(std::move(result), loop.is_loop_thread());
    });
}

/// 条件等待文件出现（不依赖固定 sleep）。
bool wait_until_exists(const std::filesystem::path& path, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (std::filesystem::exists(path)) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return std::filesystem::exists(path);
}

/// 去掉 helper 输出行尾的 CR/LF（Windows 文本模式会写 \r\n）。
std::string strip_line_end(std::string text) {
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
        text.pop_back();
    }
    return text;
}

/// 把 CRLF 归一成 LF：helper 是普通控制台程序，MSVC 下 std::cout 文本模式会把 '\n'
/// 写成 "\r\n"，逐字断言 stdout 前必须归一，否则同一断言在 Windows CI 必红。
std::string normalize_newlines(std::string text) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n') {
            continue;
        }
        out.push_back(text[i]);
    }
    return out;
}

class ProcessRunnerTest : public ::testing::Test {
protected:
    void SetUp() override {
        child_exe_ = dztrader::this_process::exe_dir() / kChildExeName;
        ASSERT_TRUE(std::filesystem::exists(child_exe_))
            << "test helper executable missing: " << child_exe_;
        tmp_dir_ = dztrader::test::unique_temp_dir("dz_process_runner_test");
        std::filesystem::create_directories(tmp_dir_);
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(tmp_dir_, ec);
    }

    /// 以 helper 为 argv[0] 构造请求；默认超时给足（超时用例会覆盖）。
    ProcessRunner::Request make_request(std::vector<std::string> args) const {
        ProcessRunner::Request request;
        request.argv.reserve(args.size() + 1);
        request.argv.push_back(child_exe_.string());
        for (auto& arg : args) {
            request.argv.push_back(std::move(arg));
        }
        request.timeout = std::chrono::seconds(15);
        return request;
    }

    std::filesystem::path child_exe_;
    std::filesystem::path tmp_dir_;
};

// ------------------------------------------------------------
// 基本能力：输出捕获 + 退出码（非零退出码 = 命令执行失败，不是启动失败）
// ------------------------------------------------------------
TEST_F(ProcessRunnerTest, CaptureOutputAndExitCode) {
    TestIoLoop loop;
    CompletionLog log;
    ProcessRunner runner(loop.poster());

    const auto id = submit(runner, loop, log,
                           make_request({"--stdout", "child-stdout-text", "--stderr",
                                         "child-stderr-text", "--exit-code", "7"}));
    ASSERT_GT(id, 0u);
    ASSERT_TRUE(log.wait_for_size(1, std::chrono::seconds(10)));

    const auto result = log.result_at(0);
    EXPECT_EQ(result.status, ProcessRunner::Result::Status::Completed);
    EXPECT_EQ(result.exit_code, 7);
    EXPECT_NE(result.stdout_data.find("child-stdout-text"), std::string::npos);
    EXPECT_NE(result.stderr_data.find("child-stderr-text"), std::string::npos);
    EXPECT_FALSE(result.stdout_truncated);
    EXPECT_FALSE(result.stderr_truncated);
    EXPECT_GT(result.pid, 0u);
    EXPECT_TRUE(log.loop_thread_at(0)) << "completion must be posted back to the io loop";
}

// ------------------------------------------------------------
// argv 原样转递：不经 shell，不做引号 / 变量 / 元字符解释
// ------------------------------------------------------------
TEST_F(ProcessRunnerTest, ArgvPassedVerbatimWithoutShell) {
    TestIoLoop loop;
    CompletionLog log;
    ProcessRunner runner(loop.poster());

    const auto marker = tmp_dir_ / "argv-injection-marker";
    const std::string injection = "; touch " + marker.string() + " ;";
    const auto id = submit(runner, loop, log,
                           make_request({"--echo-args", "plain", "with space", "quote\"inside",
                                         "dollar$HOME", injection}));
    ASSERT_GT(id, 0u);
    ASSERT_TRUE(log.wait_for_size(1, std::chrono::seconds(10)));

    const auto result = log.result_at(0);
    ASSERT_EQ(result.status, ProcessRunner::Result::Status::Completed);
    const std::string expected =
        "arg=plain\narg=with space\narg=quote\"inside\narg=dollar$HOME\n"
        "arg=" +
        injection + "\n";
    EXPECT_EQ(normalize_newlines(result.stdout_data), expected);
    EXPECT_FALSE(std::filesystem::exists(marker))
        << "argv must be handed to the os directly, never interpreted by a shell";
}

// ------------------------------------------------------------
// 启动失败：命令不存在 / 存在但不可执行，与「执行失败（非零退出码）」可区分
// ------------------------------------------------------------
TEST_F(ProcessRunnerTest, StartFailureCommandNotFound) {
    TestIoLoop loop;
    CompletionLog log;
    ProcessRunner runner(loop.poster());

    ProcessRunner::Request request;
    request.argv = {(tmp_dir_ / "definitely-missing-binary-816").string()};
    ASSERT_GT(submit(runner, loop, log, std::move(request)), 0u);
    ASSERT_TRUE(log.wait_for_size(1, std::chrono::seconds(10)));

    const auto result = log.result_at(0);
    EXPECT_EQ(result.status, ProcessRunner::Result::Status::StartFailed);
    EXPECT_EQ(result.start_error, ProcessRunner::Result::StartError::NotFound);
    EXPECT_EQ(result.pid, 0u);
    EXPECT_FALSE(result.error_message.empty());
}

TEST_F(ProcessRunnerTest, StartFailureCommandNotExecutable) {
    TestIoLoop loop;
    CompletionLog log;
    ProcessRunner runner(loop.poster());

    const auto not_executable = tmp_dir_ / "not-executable.txt";
    {
        std::ofstream ofs(not_executable, std::ios::binary | std::ios::trunc);
        ofs << "this file is not an executable program";
    }
    ProcessRunner::Request request;
    request.argv = {not_executable.string()};
    ASSERT_GT(submit(runner, loop, log, std::move(request)), 0u);
    ASSERT_TRUE(log.wait_for_size(1, std::chrono::seconds(10)));

    const auto result = log.result_at(0);
    // 平台证据（两平台各自的 exec 失败原语）：
    // - POSIX：文件无执行位 → execve 返回 EACCES（经 boost::process v2 的 errno 回传管道）；
    // - Windows：CreateProcess 对非 PE 文件返回 ERROR_BAD_EXE_FORMAT(193)，同属「不可执行」。
    EXPECT_EQ(result.status, ProcessRunner::Result::Status::StartFailed);
    EXPECT_EQ(result.start_error, ProcessRunner::Result::StartError::NotExecutable);
    EXPECT_FALSE(result.error_message.empty());
}

TEST_F(ProcessRunnerTest, StartFailureEmptyArgv) {
    TestIoLoop loop;
    CompletionLog log;
    ProcessRunner runner(loop.poster());

    ProcessRunner::Request request;
    ASSERT_GT(submit(runner, loop, log, std::move(request)), 0u);
    ASSERT_TRUE(log.wait_for_size(1, std::chrono::seconds(10)));

    const auto result = log.result_at(0);
    EXPECT_EQ(result.status, ProcessRunner::Result::Status::StartFailed);
    EXPECT_EQ(result.start_error, ProcessRunner::Result::StartError::Other);
}

// ------------------------------------------------------------
// 超时：终止进程并报告 TimedOut（可区分于非零退出码）
// ------------------------------------------------------------
TEST_F(ProcessRunnerTest, TimeoutTerminatesProcessAndReportsTimedOut) {
    TestIoLoop loop;
    CompletionLog log;
    ProcessRunner runner(loop.poster());

    const auto end_marker = tmp_dir_ / "timeout-end-marker";
    auto request = make_request({"--sleep-ms", "600", "--end-marker", end_marker.string()});
    request.timeout = std::chrono::milliseconds(100);
    const auto started_at = std::chrono::steady_clock::now();
    ASSERT_GT(submit(runner, loop, log, std::move(request)), 0u);
    ASSERT_TRUE(log.wait_for_size(1, std::chrono::seconds(5)));
    const auto elapsed = std::chrono::steady_clock::now() - started_at;

    EXPECT_EQ(log.result_at(0).status, ProcessRunner::Result::Status::TimedOut);
    EXPECT_LT(elapsed, std::chrono::seconds(2)) << "timeout must not wait for the child to finish";
    // 超时后进程必须真的被终止：若还活着，它会在 600ms 时写下 end marker。
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    EXPECT_FALSE(std::filesystem::exists(end_marker))
        << "timed out child process was left running after termination";
}

// ------------------------------------------------------------
// 有界输出：超出上限的部分丢弃，内存不无界增长，读取不阻塞子进程
// ------------------------------------------------------------
TEST_F(ProcessRunnerTest, OutputIsBoundedAndDrained) {
    TestIoLoop loop;
    CompletionLog log;
    ProcessRunner runner(loop.poster());

    auto request = make_request({"--flood-bytes", "100000", "--flood-stderr-bytes", "100000"});
    request.max_output_bytes = 1024;
    ASSERT_GT(submit(runner, loop, log, std::move(request)), 0u);
    ASSERT_TRUE(log.wait_for_size(1, std::chrono::seconds(10)));

    const auto result = log.result_at(0);
    EXPECT_EQ(result.status, ProcessRunner::Result::Status::Completed);
    EXPECT_EQ(result.stdout_data.size(), 1024u);
    EXPECT_TRUE(result.stdout_truncated);
    // 两个流各自有界：stderr 与 stdout 走同一条有界保留路径，断言必须对称，否则
    // 「只保留 stdout、stderr 无界」这类回归能存活。
    EXPECT_EQ(result.stderr_data.size(), 1024u);
    EXPECT_TRUE(result.stderr_truncated);
}

// ------------------------------------------------------------
// 并发：多个命令同时跑（专用线程上的多路复用，不是串行排队）
// ------------------------------------------------------------
TEST_F(ProcessRunnerTest, MultipleCommandsRunConcurrently) {
    TestIoLoop loop;
    CompletionLog log;
    ProcessRunner runner(loop.poster());

    std::vector<std::filesystem::path> start_markers;
    std::vector<std::filesystem::path> release_files;
    for (int i = 0; i < 3; ++i) {
        const auto start_marker = tmp_dir_ / ("concurrent-start-" + std::to_string(i));
        const auto release_file = tmp_dir_ / ("concurrent-release-" + std::to_string(i));
        start_markers.push_back(start_marker);
        release_files.push_back(release_file);
        auto request = make_request({"--start-marker", start_marker.string(), "--wait-file",
                                     release_file.string(), "--wait-timeout-ms", "20000"});
        request.timeout = std::chrono::seconds(20);
        ASSERT_GT(submit(runner, loop, log, std::move(request)), 0u);
    }
    // 三个子进程都进入等待 = 它们同时在跑；若串行执行，第一个未释放前其余永远起不来。
    for (const auto& start_marker : start_markers) {
        ASSERT_TRUE(wait_until_exists(start_marker, std::chrono::seconds(10)))
            << "child did not start: " << start_marker;
    }
    for (const auto& release_file : release_files) {
        std::ofstream ofs(release_file, std::ios::binary | std::ios::trunc);
        ofs << "go";
    }
    ASSERT_TRUE(log.wait_for_size(3, std::chrono::seconds(10)));
    for (std::size_t i = 0; i < 3; ++i) {
        EXPECT_EQ(log.result_at(i).status, ProcessRunner::Result::Status::Completed);
    }
}

// ------------------------------------------------------------
// 不阻塞 IO 线程：submit 立即返回，命令执行期间 IO 循环仍能处理其它任务
// ------------------------------------------------------------
TEST_F(ProcessRunnerTest, IoLoopKeepsRunningWhileCommandRuns) {
    TestIoLoop loop;
    CompletionLog log;
    ProcessRunner runner(loop.poster());

    const auto submit_started_at = std::chrono::steady_clock::now();
    const auto id = submit(runner, loop, log, make_request({"--sleep-ms", "500"}));
    const auto submit_elapsed = std::chrono::steady_clock::now() - submit_started_at;
    ASSERT_GT(id, 0u);
    EXPECT_LT(submit_elapsed, std::chrono::milliseconds(100))
        << "submit must return immediately instead of running the command inline";

    // 命令还在跑（>=500ms）时，IO 线程必须能处理新任务。
    std::promise<void> io_task_ran;
    auto io_task_done = io_task_ran.get_future();
    loop.post([&io_task_ran]() { io_task_ran.set_value(); });
    EXPECT_EQ(io_task_done.wait_for(std::chrono::milliseconds(400)), std::future_status::ready)
        << "io loop was blocked while the external command was running";

    ASSERT_TRUE(log.wait_for_size(1, std::chrono::seconds(10)));
    EXPECT_EQ(log.result_at(0).status, ProcessRunner::Result::Status::Completed);
    EXPECT_TRUE(log.loop_thread_at(0));
}

// ------------------------------------------------------------
// 取消：在跑命令被终止，状态为 Canceled（可区分于 TimedOut）
// ------------------------------------------------------------
TEST_F(ProcessRunnerTest, CancelTerminatesRunningCommand) {
    TestIoLoop loop;
    CompletionLog log;
    ProcessRunner runner(loop.poster());

    const auto end_marker = tmp_dir_ / "cancel-end-marker";
    auto request = make_request({"--sleep-ms", "600", "--end-marker", end_marker.string()});
    const auto id = submit(runner, loop, log, std::move(request));
    ASSERT_GT(id, 0u);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_TRUE(runner.cancel(id));
    ASSERT_TRUE(log.wait_for_size(1, std::chrono::seconds(5)));
    EXPECT_EQ(log.result_at(0).status, ProcessRunner::Result::Status::Canceled);

    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    EXPECT_FALSE(std::filesystem::exists(end_marker))
        << "canceled child process was left running after termination";
    EXPECT_FALSE(runner.cancel(id)) << "cancel of a finished job must be rejected";
}

// ------------------------------------------------------------
// 关停：终止在跑命令、交付 Canceled、拒绝新提交、join 专用线程（幂等）
// ------------------------------------------------------------
TEST_F(ProcessRunnerTest, StopTerminatesInFlightCommandBeforeReturning) {
    TestIoLoop loop;
    CompletionLog log;
    auto runner = std::make_unique<ProcessRunner>(loop.poster());

    const auto end_marker = tmp_dir_ / "stop-end-marker";
    auto request = make_request({"--sleep-ms", "600", "--end-marker", end_marker.string()});
    ASSERT_GT(submit(*runner, loop, log, std::move(request)), 0u);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_TRUE(runner->running());

    const auto stop_started_at = std::chrono::steady_clock::now();
    runner->stop();
    const auto stop_elapsed = std::chrono::steady_clock::now() - stop_started_at;
    EXPECT_LT(stop_elapsed, std::chrono::seconds(1)) << "stop must not wait for the command";
    EXPECT_FALSE(runner->running());
    // 关停回调在 stop() 返回前交付（IO 循环此时已不可用）。
    EXPECT_EQ(log.size(), 1u);
    EXPECT_EQ(log.result_at(0).status, ProcessRunner::Result::Status::Canceled);

    // 关停后拒绝新提交且不回调；再次 stop() 幂等。
    EXPECT_EQ(submit(*runner, loop, log, make_request({"--stdout", "late"})), 0u);
    runner->stop();
    EXPECT_EQ(log.size(), 1u);

    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    EXPECT_FALSE(std::filesystem::exists(end_marker))
        << "in-flight child process was left running after runner stop";
}

// ------------------------------------------------------------
// 工作目录：子进程 cwd 按请求生效
// ------------------------------------------------------------
TEST_F(ProcessRunnerTest, WorkingDirectoryIsApplied) {
    TestIoLoop loop;
    CompletionLog log;
    ProcessRunner runner(loop.poster());

    auto request = make_request({"--print-cwd"});
    request.working_dir = tmp_dir_;
    ASSERT_GT(submit(runner, loop, log, std::move(request)), 0u);
    ASSERT_TRUE(log.wait_for_size(1, std::chrono::seconds(10)));

    const auto result = log.result_at(0);
    ASSERT_EQ(result.status, ProcessRunner::Result::Status::Completed);
    ASSERT_EQ(result.stdout_data.rfind("cwd=", 0), 0u) << result.stdout_data;
    const auto printed = std::filesystem::path(strip_line_end(result.stdout_data.substr(4)));
    EXPECT_EQ(std::filesystem::weakly_canonical(printed),
              std::filesystem::weakly_canonical(tmp_dir_));
}

}  // namespace
}  // namespace dztrader::webui
