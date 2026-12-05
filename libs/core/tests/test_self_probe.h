#ifndef DZTRADER_CORE_TESTS_TEST_SELF_PROBE_H_
#define DZTRADER_CORE_TESTS_TEST_SELF_PROBE_H_

/**
 * @file test_self_probe.h
 * @brief 自派子进程探针：`run_self_probe()` + 探针子命令字面量（#516 / #633 C6）。
 *
 * 为什么单独成头而不并入 `test_temp_dir.h`：两者复用面完全不同。`test_temp_dir.h` 是
 * **全仓**测试复用件（任何叶子库都该能直接 include，只读临时目录名字、零模块依赖）；
 * 本头依赖 Boost.Process（自派进程）与 dzcore 的 `this_process::exe_path()`，只有 dzcore
 * 自己的测试用得起。放在一起的后果是叶子库为用一个目录名被迫拖进 Boost + dzcore，
 * #627 的 `libs/platformstore` 测试因此自带了一份 `unique_temp_dir` 副本（#136 违反）。
 *
 * 与 `test_temp_dir.h` 的关系：本头**不 include** 它。需要两者的用例各自 include ——
 * `temp_dir_test.cpp` 同时用 `ScopedTempDir`（老头）与 `run_self_probe()`（本头），
 * 让它显式写两行 include，比靠本头转手引入老头更清楚谁依赖谁。
 */

#include <dztrader/core/this_process.h>

#include <boost/asio/io_context.hpp>
#include <boost/process/v2/process.hpp>

#include <string>
#include <string_view>
#include <vector>

namespace dztrader::test {

/// 自派子进程探针的子命令：登记一个 tracked 目录并把路径写进 marker，然后正常退出。
///
/// 定义在共享头而非任一 `.cpp`：探针的**发送方**（用例）与**接收方**（`main()` 分发）
/// 必须看到同一个字面量，否则改一处就静默失配（#516 审查 §2.4）。
///
/// 它是探针协议的一部分，与 `run_self_probe()` 同头内聚：`test_main.cpp` 的分发侧只需要
/// 这个常量（不需要 Boost），但 ODR 上它必须与发送方是同一定义。
inline constexpr std::string_view kTrackedTempDirProbeFlag = "--temp-dir-tracked-probe";

/// 以「本测试二进制 + args」自派一个子进程并等它退出，返回退出码
/// （-1 表示进程无法启动）。
///
/// 用途：行为只在本进程**退出时**可观察（如 atexit 清理）、或结果被进程级缓存锚定
/// （如 this_process 的 app_root），进程内无从断言，只能另起一个进程跑一遍再在父进程
/// 里看退出码 / 落盘产物。子命令由被测二进制的 `main()` 自行分发。
///
/// 不用 `std::system`：Windows 上 `cmd /c` 会剥掉命令首尾引号，路径含空格时解析失败；
/// Boost.Process v2 直接 posix_spawn/CreateProcess，跨平台一致。无超时是既有取舍
/// （卡死的探针会挂住门禁），调用方须保证分发侧不会无限等待。
inline int run_self_probe(const std::vector<std::string>& args) {
    try {
        boost::asio::io_context ioc;
        boost::process::v2::process proc(ioc, dztrader::this_process::exe_path().string(), args);
        return proc.wait();
    } catch (...) {
        return -1;
    }
}

}  // namespace dztrader::test

#endif  // DZTRADER_CORE_TESTS_TEST_SELF_PROBE_H_
