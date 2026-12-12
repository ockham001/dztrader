/**
 * @file process_runner_test_child.cpp
 * @brief ProcessRunner 集成测试的辅助进程（#816）。
 *
 * 为什么需要独立可执行文件而不是用系统命令（sleep / echo / cat）：本类要验证的是
 * 「起一个外部可执行文件、按 argv 原样转递、捕获两个输出流、拿退出码、超时/取消后
 * 进程确实被终止」。系统命令在两平台上的名字、输出与退出码都不同（Windows 没有
 * sleep，echo/cat 行为也有差异），用一个自建的确定性 helper 才能让同一组用例在
 * Linux GCC 与 Windows MSVC 上断言同一件事。
 *
 * 参数（全部可选，按出现顺序执行）：
 *   --start-marker PATH   启动后立刻写一个 marker 文件（证明进程真的跑起来了）
 *   --print-cwd           向 stdout 打印 `cwd=<当前工作目录>`
 *   --echo-args           向 stdout 打印其后每个实参，每行 `arg=<原文>`
 *   --wait-file PATH      阻塞轮询直到 PATH 存在（并发用例用它证明多个子进程同时在跑）
 *   --wait-timeout-ms N   上一条轮询的上限，默认 10000
 *   --sleep-ms N          睡眠 N 毫秒
 *   --stdout TEXT         把 TEXT 原样写到 stdout
 *   --stderr TEXT         把 TEXT 原样写到 stderr
 *   --flood-bytes N       向 stdout 写 N 个 'x'（有界输出用例）
 *   --flood-stderr-bytes N 向 stderr 写 N 个 'x'（stderr 有界同源用例）
 *   --end-marker PATH     收尾前写 marker（被终止时不会出现，用于证明「真的杀掉了」）
 *   --exit-code N         以 N 退出，默认 0
 *
 * 未知参数：向 stderr 写一行并返回 2（正常用例不会触发）。
 */

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>

namespace {

/// 写一个 marker 文件；父进程用例用它的「出现 / 不出现」作可观察副作用。
void write_marker(const std::string& path) {
    if (path.empty()) {
        return;
    }
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    ofs << "marker";
}

/// 轮询等待文件出现（每 10ms 一次），最多 timeout_ms；返回是否等到。
bool wait_file(const std::string& path, long long timeout_ms) {
    if (path.empty()) {
        return true;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (std::filesystem::exists(path)) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return std::filesystem::exists(path);
}

}  // namespace

int main(int argc, char* argv[]) {
    std::string start_marker;
    std::string end_marker;
    std::string wait_file_path;
    std::string stdout_text;
    std::string stderr_text;
    long long wait_timeout_ms = 10000;
    long long sleep_ms = 0;
    long long flood_bytes = 0;
    long long flood_stderr_bytes = 0;
    long long exit_code = 0;
    bool print_cwd = false;

    for (int i = 1; i < argc; ++i) {
        const std::string flag = argv[i];
        auto take_value = [&](std::string& out) -> bool {
            if (i + 1 >= argc) {
                return false;
            }
            out = argv[++i];
            return true;
        };
        auto take_number = [&](long long& out) -> bool {
            std::string text;
            if (!take_value(text)) {
                return false;
            }
            out = std::strtoll(text.c_str(), nullptr, 10);
            return true;
        };
        if (flag == "--start-marker") {
            if (!take_value(start_marker)) {
                std::cerr << "missing value for --start-marker\n";
                return 2;
            }
        } else if (flag == "--end-marker") {
            if (!take_value(end_marker)) {
                std::cerr << "missing value for --end-marker\n";
                return 2;
            }
        } else if (flag == "--wait-file") {
            if (!take_value(wait_file_path)) {
                std::cerr << "missing value for --wait-file\n";
                return 2;
            }
        } else if (flag == "--wait-timeout-ms") {
            if (!take_number(wait_timeout_ms)) {
                std::cerr << "missing value for --wait-timeout-ms\n";
                return 2;
            }
        } else if (flag == "--sleep-ms") {
            if (!take_number(sleep_ms)) {
                std::cerr << "missing value for --sleep-ms\n";
                return 2;
            }
        } else if (flag == "--stdout") {
            if (!take_value(stdout_text)) {
                std::cerr << "missing value for --stdout\n";
                return 2;
            }
        } else if (flag == "--stderr") {
            if (!take_value(stderr_text)) {
                std::cerr << "missing value for --stderr\n";
                return 2;
            }
        } else if (flag == "--flood-bytes") {
            if (!take_number(flood_bytes)) {
                std::cerr << "missing value for --flood-bytes\n";
                return 2;
            }
        } else if (flag == "--flood-stderr-bytes") {
            if (!take_number(flood_stderr_bytes)) {
                std::cerr << "missing value for --flood-stderr-bytes\n";
                return 2;
            }
        } else if (flag == "--exit-code") {
            if (!take_number(exit_code)) {
                std::cerr << "missing value for --exit-code\n";
                return 2;
            }
        } else if (flag == "--print-cwd") {
            print_cwd = true;
        } else if (flag == "--echo-args") {
            // 打印其后的每个实参（不打印本 flag 及其之前的内容），供「argv 原样转递、
            // 不经 shell 解释」用例逐字断言。
            for (int j = i + 1; j < argc; ++j) {
                std::cout << "arg=" << argv[j] << "\n";
            }
            i = argc;
        } else {
            std::cerr << "unknown argument: " << flag << "\n";
            return 2;
        }
    }

    write_marker(start_marker);
    if (print_cwd) {
        std::cout << "cwd=" << std::filesystem::current_path().string() << "\n";
    }
    if (!wait_file(wait_file_path, wait_timeout_ms)) {
        std::cerr << "wait-file timed out: " << wait_file_path << "\n";
        return 3;
    }
    if (sleep_ms > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
    }
    if (!stdout_text.empty()) {
        std::cout << stdout_text;
    }
    if (!stderr_text.empty()) {
        std::cerr << stderr_text;
    }
    if (flood_bytes > 0) {
        std::string chunk(4096, 'x');
        long long remaining = flood_bytes;
        while (remaining > 0) {
            const auto take = static_cast<std::size_t>(remaining < 4096 ? remaining : 4096);
            std::cout.write(chunk.data(), static_cast<std::streamsize>(take));
            remaining -= static_cast<long long>(take);
        }
    }
    if (flood_stderr_bytes > 0) {
        std::string chunk(4096, 'x');
        long long remaining = flood_stderr_bytes;
        while (remaining > 0) {
            const auto take = static_cast<std::size_t>(remaining < 4096 ? remaining : 4096);
            std::cerr.write(chunk.data(), static_cast<std::streamsize>(take));
            remaining -= static_cast<long long>(take);
        }
    }
    std::cout.flush();
    std::cerr.flush();
    write_marker(end_marker);
    return static_cast<int>(exit_code);
}
